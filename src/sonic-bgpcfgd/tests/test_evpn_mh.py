from unittest.mock import MagicMock

from bgpcfgd.directory import Directory
from bgpcfgd.template import TemplateFabric
from bgpcfgd.managers_evpn_mh import EvpnMhEsMgr, EvpnMhGlobalMgr


def constructor(port_channels=None):
    common_objs = {
        'directory': Directory(),
        'cfg_mgr':   MagicMock(),
        'tf':        TemplateFabric(),
        'constants': {},
    }
    mgr = EvpnMhEsMgr(common_objs, "CONFIG_DB", "EVPN_ETHERNET_SEGMENT")
    for name, data in (port_channels or {}).items():
        mgr.directory.put("CONFIG_DB", "PORTCHANNEL", name, data)
    return mgr


def op_test(mgr, op, args, expected_cmds):
    op_test.pushed = None

    def push_list_checker(cmds):
        op_test.pushed = cmds
        return True
    mgr.cfg_mgr.push_list = push_list_checker

    if op == 'SET':
        assert mgr.set_handler(*args) is True
    else:
        mgr.del_handler(*args)
    mgr.cfg_mgr.push_list = MagicMock()

    assert op_test.pushed == expected_cmds


TYPE_3 = {"type": "TYPE_3_MAC_BASED", "esi": "AUTO", "df_pref": "50000"}
PC121 = {"PortChannel121": {"system_mac": "02:00:00:00:01:21"}}


def test_type_3_segment_uses_the_port_id_and_system_mac():
    mgr = constructor(PC121)
    op_test(mgr, 'SET', ("PortChannel121", TYPE_3),
            expected_cmds=["interface PortChannel121",
                           "evpn mh es-id 121",
                           "evpn mh es-sys-mac 02:00:00:00:01:21",
                           "evpn mh es-df-pref 50000"])


def test_type_0_segment_uses_the_operator_esi():
    mgr = constructor()
    op_test(mgr, 'SET', ("PortChannel121",
                         {"type": "TYPE_0_OPERATOR_CONFIGURED",
                          "esi": "00:11:22:33:44:55:66:77:88:99",
                          "df_pref": "40000"}),
            expected_cmds=["interface PortChannel121",
                           "evpn mh es-id 00:11:22:33:44:55:66:77:88:99",
                           "evpn mh es-df-pref 40000"])


def test_type_0_segment_without_a_df_pref_configures_only_the_esi():
    mgr = constructor()
    op_test(mgr, 'SET', ("PortChannel121",
                         {"type": "TYPE_0_OPERATOR_CONFIGURED",
                          "esi": "00:11:22:33:44:55:66:77:88:99"}),
            expected_cmds=["interface PortChannel121",
                           "evpn mh es-id 00:11:22:33:44:55:66:77:88:99"])


def test_missing_system_mac_defers_until_the_portchannel_arrives():
    """A type 3 ESI is built from the PortChannel system MAC, which lives in
    PORTCHANNEL and can reach bgpcfgd after the segment does. Programming the
    segment without it would give the two PEs different ESIs, so the segment
    waits and is programmed once the system MAC is there."""
    mgr = constructor()
    assert mgr.set_handler("PortChannel121", TYPE_3) is False

    mgr.directory.put("CONFIG_DB", "PORTCHANNEL", "PortChannel121",
                      {"system_mac": "02:00:00:00:01:21"})
    op_test(mgr, 'SET', ("PortChannel121", TYPE_3),
            expected_cmds=["interface PortChannel121",
                           "evpn mh es-id 121",
                           "evpn mh es-sys-mac 02:00:00:00:01:21",
                           "evpn mh es-df-pref 50000"])


def test_a_different_portchannel_does_not_satisfy_the_system_mac():
    """The dependency is on the table, so any PortChannel makes the slot exist.
    The lookup has to be for this interface."""
    mgr = constructor({"PortChannel999": {"system_mac": "02:00:00:00:09:99"}})
    assert mgr.set_handler("PortChannel121", TYPE_3) is False


def test_df_pref_is_optional():
    mgr = constructor(PC121)
    op_test(mgr, 'SET', ("PortChannel121", {"type": "TYPE_3_MAC_BASED", "esi": "AUTO"}),
            expected_cmds=["interface PortChannel121",
                           "evpn mh es-id 121",
                           "evpn mh es-sys-mac 02:00:00:00:01:21"])


def test_reapplying_the_same_segment_is_a_no_op():
    mgr = constructor(PC121)
    op_test(mgr, 'SET', ("PortChannel121", TYPE_3),
            expected_cmds=["interface PortChannel121",
                           "evpn mh es-id 121",
                           "evpn mh es-sys-mac 02:00:00:00:01:21",
                           "evpn mh es-df-pref 50000"])
    op_test(mgr, 'SET', ("PortChannel121", TYPE_3), expected_cmds=None)


def test_changing_the_df_pref_is_pushed():
    mgr = constructor(PC121)
    op_test(mgr, 'SET', ("PortChannel121", TYPE_3),
            expected_cmds=["interface PortChannel121",
                           "evpn mh es-id 121",
                           "evpn mh es-sys-mac 02:00:00:00:01:21",
                           "evpn mh es-df-pref 50000"])
    changed = dict(TYPE_3, df_pref="40000")
    op_test(mgr, 'SET', ("PortChannel121", changed),
            expected_cmds=["interface PortChannel121",
                           "evpn mh es-id 121",
                           "evpn mh es-sys-mac 02:00:00:00:01:21",
                           "evpn mh es-df-pref 40000"])


def test_type_0_without_an_esi_configures_nothing():
    mgr = constructor()
    op_test(mgr, 'SET', ("PortChannel121",
                         {"type": "TYPE_0_OPERATOR_CONFIGURED", "esi": "AUTO"}),
            expected_cmds=None)


def test_unknown_type_configures_nothing():
    mgr = constructor(PC121)
    op_test(mgr, 'SET', ("PortChannel121", {"type": "TYPE_9", "esi": "AUTO"}),
            expected_cmds=None)


def test_deleting_the_segment_withdraws_it():
    mgr = constructor(PC121)
    op_test(mgr, 'SET', ("PortChannel121", TYPE_3),
            expected_cmds=["interface PortChannel121",
                           "evpn mh es-id 121",
                           "evpn mh es-sys-mac 02:00:00:00:01:21",
                           "evpn mh es-df-pref 50000"])
    op_test(mgr, 'DEL', ("PortChannel121",),
            expected_cmds=["interface PortChannel121",
                           "no evpn mh es-sys-mac",
                           "no evpn mh es-df-pref",
                           "no evpn mh es-id"])


def test_deleting_an_unknown_segment_is_a_no_op():
    mgr = constructor()
    op_test(mgr, 'DEL', ("PortChannel199",), expected_cmds=None)


def test_a_system_mac_change_reaches_frr():
    """FRR already has the segment when its PortChannel system MAC changes; the
    new MAC must follow, or the two PEs end up with different ESIs."""
    mgr = constructor(PC121)
    op_test(mgr, 'SET', ("PortChannel121", TYPE_3),
            expected_cmds=["interface PortChannel121",
                           "evpn mh es-id 121",
                           "evpn mh es-sys-mac 02:00:00:00:01:21",
                           "evpn mh es-df-pref 50000"])
    pushed = []
    mgr.cfg_mgr.push_list = lambda cmds: pushed.append(cmds) or True

    mgr.directory.put("CONFIG_DB", "PORTCHANNEL", "PortChannel121",
                      {"system_mac": "02:00:00:00:01:99"})
    assert pushed == [["interface PortChannel121",
                       "evpn mh es-id 121",
                       "evpn mh es-sys-mac 02:00:00:00:01:99",
                       "evpn mh es-df-pref 50000"]]

    mgr.directory.put("CONFIG_DB", "PORTCHANNEL", "PortChannel122",
                      {"system_mac": "02:00:00:00:01:22"})
    assert len(pushed) == 1


def test_a_deleted_segment_is_not_reapplied():
    mgr = constructor(PC121)
    op_test(mgr, 'SET', ("PortChannel121", TYPE_3),
            expected_cmds=["interface PortChannel121",
                           "evpn mh es-id 121",
                           "evpn mh es-sys-mac 02:00:00:00:01:21",
                           "evpn mh es-df-pref 50000"])
    mgr.del_handler("PortChannel121")
    pushed = []
    mgr.cfg_mgr.push_list = lambda cmds: pushed.append(cmds) or True

    mgr.directory.put("CONFIG_DB", "PORTCHANNEL", "PortChannel121",
                      {"system_mac": "02:00:00:00:01:99"})
    assert pushed == []


def global_constructor():
    common_objs = {
        'directory': Directory(),
        'cfg_mgr':   MagicMock(),
        'tf':        TemplateFabric(),
        'constants': {},
    }
    return EvpnMhGlobalMgr(common_objs, "CONFIG_DB", "EVPN_MH_GLOBAL")


TIMERS = {"mac_holdtime": "5", "neigh_holdtime": "6", "startup_delay": "30"}


def test_timers_are_pushed_to_zebra():
    mgr = global_constructor()
    op_test(mgr, 'SET', ("default", TIMERS),
            expected_cmds=["evpn mh mac-holdtime 5",
                           "evpn mh neigh-holdtime 6",
                           "evpn mh startup-delay 30"])


def test_only_changed_timers_are_pushed():
    mgr = global_constructor()
    op_test(mgr, 'SET', ("default", TIMERS),
            expected_cmds=["evpn mh mac-holdtime 5",
                           "evpn mh neigh-holdtime 6",
                           "evpn mh startup-delay 30"])
    op_test(mgr, 'SET', ("default", TIMERS), expected_cmds=None)
    op_test(mgr, 'SET', ("default", dict(TIMERS, mac_holdtime="60")),
            expected_cmds=["evpn mh mac-holdtime 60"])


def test_a_removed_timer_goes_back_to_the_zebra_default():
    mgr = global_constructor()
    op_test(mgr, 'SET', ("default", TIMERS),
            expected_cmds=["evpn mh mac-holdtime 5",
                           "evpn mh neigh-holdtime 6",
                           "evpn mh startup-delay 30"])
    op_test(mgr, 'SET', ("default", {"mac_holdtime": "5"}),
            expected_cmds=["no evpn mh neigh-holdtime 6",
                           "no evpn mh startup-delay 30"])


def test_deleting_the_entry_resets_every_timer():
    mgr = global_constructor()
    op_test(mgr, 'SET', ("default", {"startup_delay": "30"}),
            expected_cmds=["evpn mh startup-delay 30"])
    op_test(mgr, 'DEL', ("default",), expected_cmds=["no evpn mh startup-delay 30"])
    op_test(mgr, 'DEL', ("default",), expected_cmds=None)


def test_an_invalid_timer_is_ignored():
    mgr = global_constructor()
    op_test(mgr, 'SET', ("default", {"startup_delay": "30"}),
            expected_cmds=["evpn mh startup-delay 30"])
    op_test(mgr, 'SET', ("default", {"startup_delay": "soon", "mac_holdtime": "5"}),
            expected_cmds=["evpn mh mac-holdtime 5"])


def test_keys_other_than_default_are_ignored():
    mgr = global_constructor()
    op_test(mgr, 'SET', ("other", TIMERS), expected_cmds=None)
    op_test(mgr, 'DEL', ("other",), expected_cmds=None)
