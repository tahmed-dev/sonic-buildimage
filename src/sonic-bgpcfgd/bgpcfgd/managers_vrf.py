from .log import log_err, log_debug, log_warn
from .manager import Manager

class VRFMgr(Manager):
    """ This class populates the Directory with VRF table data from APPL_DB.
        Other managers (e.g. SRv6) can use this to check VRF dependency before
        pushing configuration that requires the VRF to exist.
    """
    def __init__(self, common_objs, db, table):
        """
        Initialize the object
        :param common_objs: common object dictionary
        :param db: name of the db
        :param table: name of the table in the db
        """
        super(VRFMgr, self).__init__(
            common_objs,
            [],
            db,
            table,
        )

    def set_handler(self, key, data):
        """ Implementation of 'SET' command - store VRF in directory """
        log_debug("VRFMgr VRF config: {} | {}".format(key, data))
        self.directory.put(self.db_name, self.table_name, key, data)
        return True

    def del_handler(self, key):
        """ Implementation of 'DEL' command - remove VRF from directory """
        log_debug("VRFMgr VRF de-config: {}".format(key))
        self.directory.remove(self.db_name, self.table_name, key)


class VrfMgr(Manager):
    """ This class binds an L3VNI to a VRF when the VRF table is updated """
    def __init__(self, common_objs, db, table):
        """
        Initialize the object
        :param common_objs: common object dictionary
        :param db: name of the db
        :param table: name of the table in the db
        """
        super(VrfMgr, self).__init__(
            common_objs,
            [],
            db,
            table,
        )
        self.vrf_vni = {}

    def set_handler(self, key, data):
        vrf = key
        vni = data.get("vni", "0")

        if not vni.isdigit():
            log_err("VrfMgr:: invalid vni '%s' for vrf %s" % (vni, vrf))
            return True

        old_vni = self.vrf_vni.get(vrf)

        # A vni of 0 is how the VRF to VNI mapping is withdrawn.
        if vni == "0":
            if old_vni is None:
                return True
            del self.vrf_vni[vrf]
            self.cfg_mgr.push_list(["vrf %s" % vrf, "no vni %s" % old_vni])
            log_debug("VrfMgr:: removed vni %s from vrf %s" % (old_vni, vrf))
            return True

        if old_vni == vni:
            return True

        cmds = ["vrf %s" % vrf]
        if old_vni is not None:
            cmds.append("no vni %s" % old_vni)
        cmds.append("vni %s" % vni)

        self.vrf_vni[vrf] = vni
        self.cfg_mgr.push_list(cmds)
        log_debug("VrfMgr:: set vni %s on vrf %s" % (vni, vrf))
        return True

    def del_handler(self, key):
        vrf = key
        old_vni = self.vrf_vni.pop(vrf, None)
        if old_vni is None:
            return
        self.cfg_mgr.push_list(["vrf %s" % vrf, "no vni %s" % old_vni])
        log_debug("VrfMgr:: removed vni %s with vrf %s" % (old_vni, vrf))
