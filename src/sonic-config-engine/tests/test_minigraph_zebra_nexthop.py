import os
import shutil
import tempfile
from unittest import TestCase

from lxml import etree as ET
from lxml.etree import QName

import minigraph


def qn(tag):
    return str(QName(minigraph.ns, tag))


def qn1(tag):
    return str(QName(minigraph.ns1, tag))


class TestMinigraphZebraNexthop(TestCase):
    """ The ZebraNexthop device property sets DEVICE_METADATA zebra_nexthop """

    def setUp(self):
        self.test_dir = os.path.dirname(os.path.realpath(__file__))
        self.sample_graph = os.path.join(self.test_dir, 't0-sample-graph.xml')
        self.port_config = os.path.join(self.test_dir, 't0-sample-port-config.ini')
        self.tmp_dir = tempfile.mkdtemp()

    def tearDown(self):
        shutil.rmtree(self.tmp_dir)

    def parse(self, value=None):
        tree = ET.parse(self.sample_graph)
        if value is not None:
            for device in tree.getroot().find(qn('MetadataDeclaration')).find(qn('Devices')):
                if device.findtext(qn1('Name')) == 'switch-t0':
                    device_property = ET.SubElement(device.find(qn1('Properties')), qn1('DeviceProperty'))
                    ET.SubElement(device_property, qn1('Name')).text = 'ZebraNexthop'
                    ET.SubElement(device_property, qn1('Value')).text = value
        path = os.path.join(self.tmp_dir, 'minigraph.xml')
        tree.write(path)
        return minigraph.parse_xml(path, port_config_file=self.port_config)['DEVICE_METADATA']['localhost']

    def test_zebra_nexthop_from_property(self):
        for value in ('disabled', 'enabled'):
            with self.subTest(value=value):
                self.assertEqual(self.parse(value)['zebra_nexthop'], value)

    def test_no_property_leaves_the_default(self):
        self.assertNotIn('zebra_nexthop', self.parse())

    def test_unknown_value_is_ignored(self):
        self.assertNotIn('zebra_nexthop', self.parse('off'))
