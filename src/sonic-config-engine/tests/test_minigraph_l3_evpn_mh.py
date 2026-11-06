import os
import shutil
import tempfile
from unittest import TestCase

from lxml import etree as ET
from lxml.etree import QName

import minigraph
import tests.common_utils as utils


def qn(tag):
    return str(QName(minigraph.ns, tag))


def qn1(tag):
    return str(QName(minigraph.ns1, tag))


ES = {'type': 'TYPE_3_MAC_BASED', 'esi': 'AUTO'}
ES_PORTCHANNELS = ('PortChannel01', 'PortChannel02', 'PortChannel03')
SAG_VLAN_INTERFACE = {'static_anycast_gateway': 'true', 'proxy_arp': 'enabled', 'grat_arp': 'enabled'}
TIMERS = {'EvpnMhStartupDelay': '30', 'EvpnMhMacHoldtime': '5', 'EvpnMhNeighHoldtime': '5'}


class TestMinigraphL3EvpnMh(TestCase):
    """ t0-sample-graph has PortChannel01-03 in Vlan2000 (192.168.200.1/27) and
    Vlan98 (no IP), PortChannel04 in no VLAN, and only ports in Vlan1000. """

    def setUp(self):
        self.test_dir = os.path.dirname(os.path.realpath(__file__))
        self.sample_graph = os.path.join(self.test_dir, 't0-sample-graph.xml')
        self.port_config = os.path.join(self.test_dir, 't0-sample-port-config.ini')
        self.tmp_dir = tempfile.mkdtemp()

    def tearDown(self):
        shutil.rmtree(self.tmp_dir)

    def write_graph(self, subtype='L3EvpnMH', vni=None, vlan1000_id=None, properties=None):
        tree = ET.parse(self.sample_graph)
        root = tree.getroot()
        if subtype is not None:
            for device in root.find(qn('PngDec')).find(qn('Devices')):
                if device.findtext(qn('Hostname')) == 'switch-t0':
                    ET.SubElement(device, qn('SubType')).text = subtype
        for name, value in (properties or {}).items():
            for device in root.find(qn('MetadataDeclaration')).find(qn('Devices')):
                if device.findtext(qn1('Name')) == 'switch-t0':
                    device_property = ET.SubElement(device.find(qn1('Properties')), qn1('DeviceProperty'))
                    ET.SubElement(device_property, qn1('Name')).text = name
                    ET.SubElement(device_property, qn1('Value')).text = value
        dpg = root.find(qn('DpgDec')).find(qn('DeviceDataPlaneInfo'))
        if vni is not None:
            vni_element = ET.Element(qn('VNI'))
            vni_element.text = vni
            dpg.insert(0, vni_element)
        if vlan1000_id is not None:
            for vlan in dpg.find(qn('VlanInterfaces')):
                if vlan.findtext(qn('Name')) == 'Vlan1000':
                    vlan.find(qn('VlanID')).text = vlan1000_id
                    vlan.find(qn('Tag')).text = vlan1000_id
        path = os.path.join(self.tmp_dir, 'minigraph.xml')
        tree.write(path)
        return path

    def parse(self, **kwargs):
        return minigraph.parse_xml(self.write_graph(**kwargs), port_config_file=self.port_config)

    def assert_l3vni(self, result, vni):
        self.assertEqual(result['VLAN']['Vlan4000'], {'vlanid': '4000'})
        self.assertEqual(result['VXLAN_TUNNEL_MAP'], {
            ('vtep', 'map_%s_Vlan4000' % vni): {'vlan': 'Vlan4000', 'vni': vni}
        })
        self.assertEqual(result['VRF'], {'default': {'vni': vni}})

    def test_l3_evpn_mh_with_vni(self):
        result = self.parse(vni='10200')

        self.assertEqual(result['DEVICE_METADATA']['localhost']['subtype'], 'L3EvpnMH')
        self.assertEqual(result['DEVICE_METADATA']['localhost']['docker_routing_config_mode'], 'separated')
        self.assertEqual(result['VXLAN_TUNNEL'], {'vtep': {'src_ip': '10.1.0.32'}})
        self.assertEqual(result['VXLAN_EVPN_NVO'], {'nvo': {'source_vtep': 'vtep'}})
        self.assert_l3vni(result, '10200')

        self.assertEqual(result['EVPN_ETHERNET_SEGMENT'], {pc: ES for pc in ES_PORTCHANNELS})
        for pc in ES_PORTCHANNELS:
            # 10200 is 0x0027d8
            self.assertEqual(result['PORTCHANNEL'][pc]['system_mac'], '02:00:00:00:27:d8')
            self.assertEqual(result['PORTCHANNEL'][pc]['fast_rate'], 'true')
        self.assertNotIn('system_mac', result['PORTCHANNEL']['PortChannel04'])
        self.assertNotIn('fast_rate', result['PORTCHANNEL']['PortChannel04'])

        self.assertEqual(result['SAG'], {'GLOBAL': {'gateway_mac': '02:00:01:00:27:d8'}})
        self.assertEqual(result['VLAN_INTERFACE']['Vlan2000'], SAG_VLAN_INTERFACE)
        self.assertEqual(result['VLAN_INTERFACE']['Vlan1000'], {})
        self.assertNotIn('Vlan98', result['VLAN_INTERFACE'])

    def test_l3_evpn_mh_without_vni_uses_4000(self):
        result = self.parse()

        self.assert_l3vni(result, '4000')
        # 4000 is 0x000fa0
        self.assertEqual(result['PORTCHANNEL']['PortChannel01']['system_mac'], '02:00:00:00:0f:a0')
        self.assertEqual(result['SAG'], {'GLOBAL': {'gateway_mac': '02:00:01:00:0f:a0'}})

    def test_l3_evpn_mh_invalid_vni_uses_4000(self):
        for vni in ('abc', '0', '16777216'):
            with self.subTest(vni=vni):
                self.assert_l3vni(self.parse(vni=vni), '4000')

    def test_l3_evpn_mh_skips_the_l3vni_when_vlan_4000_is_in_the_minigraph(self):
        result = self.parse(vni='10200', vlan1000_id='4000')

        self.assertEqual(result['VLAN']['Vlan4000']['alias'], 'Vlan1000')
        self.assertNotIn('VXLAN_TUNNEL_MAP', result)
        self.assertNotIn('VRF', result)
        self.assertEqual(result['VXLAN_EVPN_NVO'], {'nvo': {'source_vtep': 'vtep'}})
        self.assertEqual(result['EVPN_ETHERNET_SEGMENT'], {pc: ES for pc in ES_PORTCHANNELS})

    def test_other_subtypes_are_not_copied(self):
        result = self.parse(subtype='SmartSwitch', vni='10200')

        self.assertNotIn('subtype', result['DEVICE_METADATA']['localhost'])
        for table in ('VXLAN_EVPN_NVO', 'VXLAN_TUNNEL_MAP', 'VRF', 'EVPN_ETHERNET_SEGMENT', 'SAG', 'EVPN_MH_GLOBAL'):
            self.assertNotIn(table, result)
        self.assertEqual(result['SYSTEM_DEFAULTS']['ip_decap'], {'status': 'enabled'})
        self.assertNotIn('Vlan4000', result['VLAN'])
        self.assertNotIn('system_mac', result['PORTCHANNEL']['PortChannel01'])
        self.assertEqual(result['VLAN_INTERFACE']['Vlan2000'], {})

    def test_no_subtype_adds_no_evpn_config(self):
        result = self.parse(subtype=None, vni='10200')

        self.assertNotIn('subtype', result['DEVICE_METADATA']['localhost'])
        for table in ('VXLAN_EVPN_NVO', 'VXLAN_TUNNEL_MAP', 'VRF', 'EVPN_ETHERNET_SEGMENT', 'SAG'):
            self.assertNotIn(table, result)

    def test_l3_evpn_mh_timers_from_device_properties(self):
        result = self.parse(properties=TIMERS)

        self.assertEqual(result['EVPN_MH_GLOBAL'], {
            'default': {'startup_delay': '30', 'mac_holdtime': '5', 'neigh_holdtime': '5'}
        })

    def test_l3_evpn_mh_without_timers_sets_the_sonic_startup_delay(self):
        # zebra (180 s) and teammgrd (300 s) default differently, so both get SONiC's.
        self.assertEqual(self.parse()['EVPN_MH_GLOBAL'], {'default': {'startup_delay': '300'}})

        result = self.parse(properties={'EvpnMhMacHoldtime': '5'})
        self.assertEqual(result['EVPN_MH_GLOBAL'], {'default': {'mac_holdtime': '5', 'startup_delay': '300'}})

    def test_l3_evpn_mh_ignores_timers_out_of_range(self):
        result = self.parse(properties={
            'EvpnMhStartupDelay': '3601',
            'EvpnMhMacHoldtime': '-1',
            'EvpnMhNeighHoldtime': '86400'
        })

        self.assertEqual(result['EVPN_MH_GLOBAL'], {'default': {'neigh_holdtime': '86400', 'startup_delay': '300'}})

    def test_l3_evpn_mh_disables_ip_decap(self):
        self.assertEqual(self.parse()['SYSTEM_DEFAULTS']['ip_decap'], {'status': 'disabled'})
        self.assertEqual(self.parse(subtype=None)['SYSTEM_DEFAULTS']['ip_decap'], {'status': 'enabled'})

    def test_timers_need_the_subtype(self):
        self.assertNotIn('EVPN_MH_GLOBAL', self.parse(subtype=None, properties=TIMERS))

    def test_l3_evpn_mh_config_is_valid_yang(self):
        yang = utils.YangWrapper()
        for vni, properties in (('10200', TIMERS), (None, None)):
            with self.subTest(vni=vni, properties=properties):
                graph = self.write_graph(vni=vni, properties=properties)
                self.assertTrue(yang.validate(['-m', graph, '-p', self.port_config]))
