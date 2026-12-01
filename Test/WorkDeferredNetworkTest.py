"""Check i+2 activation, producer pause, and restart with seven local nodes."""
import argparse
from pathlib import Path
import struct
import time

from VdfNetworkTest import Case, Json, Query, Require
from WorkNetworkTest import Block


def Main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--bin', type=Path, required=True)
    parser.add_argument('--work', type=Path, required=True)
    parser.add_argument('--upgrade-round', type=int, choices=(1,), help='Exercise a scheduled upgrade from a version 2 genesis')
    args = parser.parse_args()
    args.work.mkdir(parents=True, exist_ok=False)
    case = Case(args.bin.resolve(), args.work.resolve(), 'deferred', 75, 40, 200, time.monotonic() + 100)
    case.config.update(producer_rotation=True, consecutive_blocks=8, producer_timeout_slots=2,
        future_slots=1, start_time_ms=(int(time.time() * 1000) // 200 + 15) * 200,
        work_election=True, work_election_version=3, work_proof_version=2,
        work_iterations=4096, work_groups=1, work_group_size=1,
        commit_start_slot=2, commit_end_slot=4, reveal_end_slot=6, ticket_end_slot=12,
        first_proof_end_slot=18, second_ticket_end_slot=24, proof_end_slot=30,
        first_ticket_percent=99, second_ticket_percent=100, bootstrap_producers=case.public[:5])
    case.node_options = {'work-verify-threads': 1, 'compute-threads': 2,
                         'work-pause-while-producing': 1, 'committee-tx-relay': 0}
    if args.upgrade_round is not None:
        case.config['work_election_version'] = 2
        case.node_options['work-deferred-start-round'] = args.upgrade_round
    Json(case.work / 'genesis.json', case.genesis)
    paused = set()
    try:
        case.Start()
        def ReachedFourthRound():
            rows = [case.Stats(i) for i in range(7)]
            for index, row in enumerate(rows):
                work = row['vdf']
                Require(work['work_election_target_epoch'] == work['epoch'] + (2 if work['work_election_version'] >= 3 else 1), 'Wrong target round')
                if work['work_verification_paused_for_block']:
                    Require(index < 6, 'Observer paused verification')
                    if work['scheduled_producer'] == case.public[index]:
                        paused.add(index)
            return min(row['height'] for row in rows) >= 166
        case.Wait(ReachedFourthRound, 'i+2 committee activation')
        Require(len(paused) >= 3, 'Production did not pause Work verification')
        case.Stop()
        case.node_options.pop('work-deferred-start-round', None)
        case.Start(producers=())
        case.Wait(case.Converged, 'Restarted nodes converge', timeout=15)
        rows = [case.Stats(i) for i in range(7)]
        Require(all('work_next_committee_valid_tickets' in row['vdf'] for row in rows),
                'Next committee verification statistics missing after restart')
        height = min(row['height'] for row in rows)
        blocks = [Block(Query(case.ports[6], 6, struct.pack('<Q', h), raw=True)) for h in range(1, height + 1)]
        tickets = {}
        for block in blocks[1:]:
            source = (block['height'] - 2) // 40
            for ticket in block['delta']['tickets']:
                Require(ticket['epoch'] == source + 2, 'A ticket targeted the immediately following committee')
                if source == 2:
                    tickets[ticket['public_key']] = ticket
        Require(len(tickets) >= 5, 'Not enough complete tickets reached the chain')
        expected = [t['public_key'] for t in sorted(tickets.values(), key=lambda t: (t['score'], t['public_key']))[:5]]
        fourth = [block for block in blocks[1:] if (block['height'] - 2) // 40 == 4]
        Require(fourth and fourth[0]['producer'] == expected[fourth[0]['turn_number'] % 5], 'i+2 first producer differs from verified score order')
        Require(all(row['vdf']['producers'] == expected for row in rows), 'Restart changed the elected committee')
        case.report.update(status='passed', observed_paused_nodes=sorted(paused), submitted_tickets=len(tickets),
                           elected=expected, height=height)
    except BaseException as error:
        case.report.update(status='failed', error=repr(error))
        raise
    finally:
        case.Stop()
        Json(case.work / 'result.json', case.report)


if __name__ == '__main__':
    Main()
