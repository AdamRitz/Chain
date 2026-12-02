import sys
from pathlib import Path
import unittest
sys.path.insert(0, str(Path(__file__).resolve().parents[1]/'scripts'))
from test_funding import Canonical, NetworkId


class FundingConfigTests(unittest.TestCase):
    def setUp(self):
        self.value = {'enabled': True, 'chain_id': '01'*32, 'start_height': 10403,
                      'interval_blocks': 160, 'amount': 1000000000, 'accounts': ['03'*32, '02'*32]}

    def test_order_is_canonical_and_parameters_bind_network(self):
        reverse = {**self.value, 'accounts': list(reversed(self.value['accounts']))}
        self.assertEqual(NetworkId(self.value), NetworkId(reverse))
        self.assertEqual(Canonical(self.value)['accounts'], sorted(self.value['accounts']))
        for key in ['amount', 'start_height', 'interval_blocks']:
            changed = {**self.value, key: self.value[key]+1}
            self.assertNotEqual(NetworkId(changed), NetworkId(self.value))

    def test_invalid_configuration(self):
        for key, value in [('enabled', False), ('start_height', 1), ('interval_blocks', 0),
                           ('amount', True), ('amount', 2**64), ('chain_id', 'wrong'),
                           ('accounts', []), ('accounts', ['03'*32, '03'*32])]:
            with self.subTest(key=key, value=value), self.assertRaises(ValueError):
                Canonical({**self.value, key: value})
