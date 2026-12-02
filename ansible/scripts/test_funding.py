"""Public, deterministic test funding configuration; contains no private keys."""
import hashlib
import json
import re
import struct


def Canonical(value):
    if not isinstance(value, dict) or set(value) != {'enabled', 'chain_id', 'start_height', 'interval_blocks', 'amount', 'accounts'}:
        raise ValueError('Invalid test funding fields')
    if value['enabled'] is not True or not isinstance(value['chain_id'], str) or not re.fullmatch('[0-9a-f]{64}', value['chain_id']):
        raise ValueError('Invalid test funding chain ID or switch')
    for key, minimum in [('start_height', 2), ('interval_blocks', 1), ('amount', 1)]:
        if type(value[key]) is not int or not minimum <= value[key] <= 2**64-1:
            raise ValueError('Invalid test funding '+key)
    accounts = value['accounts']
    if not isinstance(accounts, list) or not 1 <= len(accounts) <= 100000 or any(
            not isinstance(key, str) or not re.fullmatch('[0-9a-f]{64}', key) for key in accounts):
        raise ValueError('Invalid test funding public keys')
    if len(set(accounts)) != len(accounts) or len(accounts)*value['amount'] > 2**64-1:
        raise ValueError('Duplicate test funding keys or supply overflow')
    return {**value, 'accounts': sorted(accounts)}


def FixedNetworkId(base, settings=None):
    settings = settings or {}
    if 'work-fixed-start-round' not in settings:
        return base
    encoded = (b'Chain/FixedSlotNetwork/v1' + bytes.fromhex(base) +
               struct.pack('<QQ', settings['work-fixed-start-round'], settings['work-fixed-start-slot']))
    return hashlib.blake2b(encoded, digest_size=32).hexdigest()


def NetworkId(value, settings=None):
    encoded = 'Chain/TestFunding/v1/'+json.dumps(Canonical(value), sort_keys=True, separators=(',', ':'))
    return FixedNetworkId(hashlib.blake2b(encoded.encode(), digest_size=32).hexdigest(), settings)
