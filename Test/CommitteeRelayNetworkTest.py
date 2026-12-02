"""Seven real Work nodes: ordinary transaction propagation and committee changes."""
import argparse
from pathlib import Path
import time

from NetworkTest import Frame, SendFrame
from VdfNetworkTest import Case, Json, Query, Require, Transaction


def Main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--bin', type=Path, required=True)
    parser.add_argument('--work', type=Path, required=True)
    args = parser.parse_args()
    root = args.work / str(time.monotonic_ns())
    root.mkdir(parents=True, exist_ok=False)
    case = Case(args.bin, root, 'committee-relay', 60, 40, 50, time.monotonic()+80)
    case.config.update(producer_rotation=True, consecutive_blocks=8, producer_timeout_slots=8,
        work_election=True, work_election_version=1, work_proof_version=2,
        work_iterations=4096, work_groups=1, work_group_size=1,
        commit_start_slot=0, commit_end_slot=2, reveal_end_slot=4,
        ticket_end_slot=20, proof_end_slot=36, bootstrap_producers=case.public[:5])
    case.node_options = {'committee-tx-relay': 0}
    Json(case.work/'genesis.json', case.genesis)
    report = case.report
    report.update(test_only_iterations=4096, transactions=[], committees=[])
    paused, resumed = {}, set()
    try:
        case.Start(producers=range(7))
        def Snapshot():
            rows = [case.Stats(index) for index in range(7)]
            for index, row in enumerate(rows):
                state = row['vdf']
                if state.get('work_generation_paused_for_block'):
                    paused.setdefault(index, state['work_computed'])
                elif index in paused and state['work_computed'] > paused[index]:
                    resumed.add(index)
            committees = [row['vdf']['producers'] for row in rows]
            if len(committees[0]) != 5 or not all(value == committees[0] for value in committees):
                return None
            if any(row['vdf']['epoch'] < 2 or row['peers'] < 6 for row in rows):
                return None
            if any(row['tx_committee_member'] != (case.public[index] in committees[0]) or
                   row['tx_relay_enabled'] == row['tx_committee_member'] for index, row in enumerate(rows)):
                return None
            return rows
        case.Wait(lambda: bool(Snapshot()), 'consistent committee and transaction forwarding roles')
        stable_checks, nonce = 0, 0
        while len(report['committees']) < 2 or stable_checks < 2 or not resumed:
            case.Budget()
            before = Snapshot()
            if not before:
                time.sleep(.02)
                continue
            committee = before[0]['vdf']['producers']
            if committee not in report['committees']:
                report['committees'].append(committee)
            ordinary = [index for index, key in enumerate(case.public) if key not in committee]
            nonce += 1
            body = Transaction(case.keys[0], bytes(case.keys[1].verify_key), 1, nonce)
            SendFrame(case.ports[ordinary[0]], 10, body)
            def Included():
                values = [Query(port, 31, body[80:112])[0] for port in case.ports]
                if any(value is None for value in values):
                    return False
                Require(all(type(value.get('committed_at_us')) is int and value['committed_at_us'] > 0
                            for value in values), 'Missing completed-write timestamp')
                return all((value['height'], value['block']) == (values[0]['height'], values[0]['block'])
                           for value in values)
            case.Wait(Included, 'transaction propagated from an ordinary node and included everywhere')
            after = Snapshot()
            if after and all(row['vdf']['epoch'] == before[0]['vdf']['epoch'] for row in before+after):
                Require(all(after[index]['tx_relay_batches'] == before[index]['tx_relay_batches']
                            for index, key in enumerate(case.public) if key in committee),
                        'A committee member initiated transaction gossip')
                Require(sum(after[index]['tx_relay_batches']-before[index]['tx_relay_batches'] for index in ordinary) > 0,
                        'Ordinary nodes did not propagate the submitted transaction')
                stable_checks += 1
            report['transactions'].append({'nonce': nonce, 'ingress': ordinary[0], 'committee': committee,
                                           'stable_checks': stable_checks})
            time.sleep(.05)
        rows = [case.Stats(index) for index in range(7)]
        Require(sum(row['compact_reconstructed'] for row in rows) > 0, 'Compact block reconstruction was not used')
        Require(all(not row['failed'] for row in rows), 'A node reported an execution failure')
        Require(all(row['tx_postprocess_threads'] == 1 for row in rows), 'Independent transaction postprocessing is disabled')
        Require(sum(row['tx_postprocess_pool']['block']['tasks'] for row in rows) > 0,
                'Native transaction registration did not use the separate worker')
        Require(sum(row['tx_postprocess_pool']['transaction']['tasks'] for row in rows) > 0,
                'Ordinary transaction relay did not use the separate worker')
        report.update(status='passed', final=rows, work_paused_nodes=sorted(paused), work_resumed_nodes=sorted(resumed))
    except BaseException as error:
        report.update(status='failed', error=f'{type(error).__name__}: {error}')
        raise
    finally:
        case.Stop()
        Json(case.work/'result.json', report)
    print('Seven-node committee transaction forwarding, rotation and compact blocks passed')


if __name__ == '__main__':
    Main()
