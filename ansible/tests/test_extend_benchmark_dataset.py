"""Preserve signed prefixes, retained keys and nonce order when extending data."""
import hashlib
import json
from pathlib import Path
import struct
import sys
import tempfile
import unittest

from nacl.signing import SigningKey

sys.path.insert(0, str(Path(__file__).resolve().parents[2]/'scripts'))
import extend_benchmark_dataset as dataset


class ExtendDatasetTests(unittest.TestCase):
    def Prepare(self, root):
        source = root/'old'
        (source/'private').mkdir(parents=True)
        keys = [SigningKey.generate() for _ in range(3)]
        private = source/'private/wallets.json'
        private.write_text(json.dumps({'wallets': [{'public_key': bytes(key.verify_key).hex(), 'seed': bytes(key).hex()} for key in keys]}))
        dataset.Initialize(private)
        dataset.Segment((0, 5, str(source/'transactions.bin')))
        genesis = source/'transactions.bin.genesis.json'
        genesis.write_text(json.dumps({'base_fee': 0, 'accounts': [
            {'public_key': bytes(key.verify_key).hex(), 'balance': 1000} for key in keys]}))
        manifest = {'schema': 2, 'format': 'native-transfer-v1', 'count': 5, 'bytes': 880,
                    'wallets': 3, 'dataset_sha256': dataset.Digest(source/'transactions.bin'),
                    'genesis_sha256': dataset.Digest(genesis), 'verified_signatures': 5}
        (source/'dataset.json').write_text(json.dumps(manifest))
        return source, keys

    def test_extension_keeps_prefix_genesis_keys_and_wallet_nonce_sequence(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            source, keys = self.Prepare(root)
            prefix = (source/'transactions.bin').read_bytes()
            result = dataset.Extend(source, root/'new', 17, workers=2)
            data = (root/'new/transactions.bin').read_bytes()
            self.assertEqual(data[:len(prefix)], prefix)
            self.assertEqual((source/'transactions.bin').read_bytes(), prefix)
            self.assertEqual((source/'private/wallets.json').read_bytes(), (root/'new/private/wallets.json').read_bytes())
            self.assertEqual((source/'transactions.bin.genesis.json').read_bytes(), (root/'new/transactions.bin.genesis.json').read_bytes())
            self.assertEqual(result['verified_signatures'], 17)
            self.assertEqual(result['dataset_sha256'], hashlib.sha256(data).hexdigest())
            for index in range(17):
                tx = data[index*176:(index+1)*176]
                self.assertEqual(struct.unpack_from('<Q', tx, 72)[0], index//3+1)
                keys[index % 3].verify_key.verify(tx[80:112], tx[112:])
            self.assertFalse(list((root/'new').glob('part-*')))
            with self.assertRaises(FileExistsError):
                dataset.Extend(source, root/'new', 17)

    def test_changed_source_rejected_before_output_is_created(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            source, _ = self.Prepare(root)
            (source/'transactions.bin').write_bytes(bytes(880))
            with self.assertRaisesRegex(ValueError, 'checksum'):
                dataset.Extend(source, root/'new', 17)
            self.assertFalse((root/'new').exists())


if __name__ == '__main__':
    unittest.main()
