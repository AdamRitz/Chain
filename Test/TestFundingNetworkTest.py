"""Activate test funding on an existing chain and replay it on another node."""
import argparse
import hashlib
import json
from pathlib import Path
import time
from NetworkTest import ExeName, Run, StartNode, StopNode, SendFrame, GetStats, GetAccount, WaitStats


def TestFunding(binary, work):
    work.mkdir(parents=True, exist_ok=False)
    wallets = [work/'old.wallet.json', work/'new.wallet.json']
    keys = [Run([binary/ExeName('sender'), '--create-wallet', path])['public_key'] for path in wallets]
    genesis = work/'genesis.json'
    genesis.write_text(json.dumps({'base_fee': 0, 'accounts': [{'public_key': keys[0], 'balance': 1000}]}))
    nodes, checks = [], []

    def Send(node, index, nonce):
        tx = work/f'tx-{index}-{nonce}.bin'
        Run([binary/ExeName('sender'), '--wallet', wallets[index], '--receiver', keys[index],
             '--amount', 1, '--nonce', nonce, '--prepare', tx])
        SendFrame(node['port'], 1, tx.read_bytes())

    try:
        leader = StartNode(binary, work, 'leader', genesis=genesis)
        nodes.append(leader)
        Send(leader, 0, 1)
        old = WaitStats(leader['port'], lambda s: s['height'] == 2)
        StopNode(leader)
        nodes.remove(leader)
        rule = {'enabled': True, 'chain_id': old['network_chain_id'], 'start_height': 3,
                'interval_blocks': 2, 'amount': 100, 'accounts': [keys[1]]}
        config = work/'test-funding.json'
        config.write_text(json.dumps(rule))
        encoded = 'Chain/TestFunding/v1/'+json.dumps(rule, sort_keys=True, separators=(',', ':'))
        network = hashlib.blake2b(encoded.encode(), digest_size=32).hexdigest()
        leader = StartNode(binary, work, 'leader', **{'test-funding': config})
        nodes.append(leader)
        state = GetStats(leader['port'])
        assert state['head'] == old['head'] and state['network_chain_id'] == network
        checks.append('future activation preserves existing history; Python and node configuration hashes agree')
        follower = StartNode(binary, work, 'follower', genesis=genesis, produce=0,
                             seed=f'127.0.0.1:{leader["port"]}', **{'test-funding': config})
        nodes.append(follower)
        WaitStats(follower['port'], lambda s: s['head'] == old['head'])
        different = work/'different-funding.json'
        different.write_text(json.dumps({**rule, 'amount': 101}))
        outsider = StartNode(binary, work, 'different', genesis=genesis, produce=0,
                             seed=f'127.0.0.1:{leader["port"]}', **{'test-funding': different})
        nodes.append(outsider)
        Send(leader, 0, 2)
        WaitStats(follower['port'], lambda s: s['height'] == 3)
        assert GetAccount(follower['port'], keys[1]) == {'exists': True, 'balance': 100, 'nonce': 0}
        Send(leader, 1, 1)
        WaitStats(follower['port'], lambda s: s['height'] == 4)
        Send(leader, 0, 3)
        WaitStats(follower['port'], lambda s: s['height'] == 5)
        for node in (leader, follower):
            assert GetAccount(node['port'], keys[1]) == {'exists': True, 'balance': 200, 'nonce': 1}
            assert GetStats(node['port'])['user_supply'] == 1200
        checks.append('new wallet uses valid signed transactions and both nodes apply periodic credits identically')
        assert GetStats(outsider['port'])['height'] == 1
        checks.append('different issuance configuration does not synchronize with this chain')
        StopNode(leader)
        nodes.remove(leader)
        leader = StartNode(binary, work, 'leader')
        nodes.append(leader)
        assert GetStats(leader['port'])['network_chain_id'] == network
        assert GetAccount(leader['port'], keys[1]) == {'exists': True, 'balance': 200, 'nonce': 1}
        checks.append('restart loads the saved rule and never credits the same block twice')
    finally:
        for node in nodes:
            StopNode(node)
    return {'passed': len(checks), 'checks': checks}


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('--bin', type=Path, required=True)
    parser.add_argument('--work', type=Path, required=True)
    args = parser.parse_args()
    print(json.dumps(TestFunding(args.bin.resolve(), args.work.resolve()/str(time.time_ns()))))
