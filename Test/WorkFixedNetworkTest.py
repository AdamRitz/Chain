"""Fixed slots with an absent producer, skipped blocks, and persisted restart."""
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
    args = parser.parse_args()
    args.work.mkdir(parents=True, exist_ok=False)
    case = Case(args.bin.resolve(), args.work.resolve(), 'fixed', 55, 40, 200, time.monotonic()+90)
    start = int(time.time()*1000)//200+20
    case.config.update(producer_rotation=True, consecutive_blocks=8, producer_timeout_slots=2,
        future_slots=1, start_time_ms=start*200,
        work_election=True, work_election_version=3, work_proof_version=2,
        work_iterations=4096, work_groups=1, work_group_size=1,
        commit_start_slot=2, commit_end_slot=4, reveal_end_slot=6, ticket_end_slot=12,
        first_proof_end_slot=18, second_ticket_end_slot=24, proof_end_slot=30,
        first_ticket_percent=99, second_ticket_percent=100, bootstrap_producers=case.public[:5])
    case.node_options = {'work-fixed-start-round': 0, 'work-fixed-start-slot': start,
        'work-verify-threads': 1, 'compute-threads': 2, 'committee-tx-relay': 0}
    Json(case.work/'genesis.json', case.genesis)
    try:
        # A is online for validation, but deliberately produces no blocks.
        case.Start(producers=(1, 2, 3, 4))
        def Advanced():
            rows = [case.Stats(i) for i in range(7)]
            return all(row['vdf'].get('work_fixed_slots') and row['vdf']['epoch'] >= 2 and
                       row['height'] >= 50 for row in rows)
        case.Wait(Advanced, 'Fixed rounds advance despite absent A', timeout=40)
        case.Stop()
        case.node_options.pop('work-fixed-start-round')
        case.node_options.pop('work-fixed-start-slot')
        case.Start(producers=())
        case.Wait(case.Converged, 'Restart restores fixed schedule and sparse chain', timeout=15)
        rows = [case.Stats(i) for i in range(7)]
        Require(all(row['vdf']['work_fixed_start_round'] == 0 and row['vdf']['work_fixed_start_slot'] == start
                    and row['db_wal_enabled'] is False for row in rows), 'Persisted schedule or WAL differs')
        height = min(row['height'] for row in rows)
        blocks = [Block(Query(case.ports[6], 6, struct.pack('<Q', h), raw=True)) for h in range(1, height+1)]
        Require(blocks[1]['slot'] >= start+8, 'Another producer took over A before its own period')
        gaps, rounds = 0, {}
        for parent, block in zip(blocks, blocks[1:]):
            offset = block['slot']-start
            epoch, position = divmod(offset, 40)
            Require(block['parent'] == parent['hash'] and block['height'] == parent['height']+1, 'Sparse parent chain differs')
            Require(block['turn_number'] == position//8 and block['turn_blocks'] == position%8+1, 'Turn depends on actual block count')
            # First two rounds cannot yet elect a replacement from historical Work.
            if epoch < 2:
                Require(block['producer'] == case.public[position//8] and position//8 != 0, 'Wrong scheduled producer')
            if parent['height'] > 1:
                Require(block['slot'] > parent['slot'], 'Slot did not advance')
                gaps += block['slot'] > parent['slot']+1
            rounds[epoch] = rounds.get(epoch, 0)+1
        Require(gaps > 0 and 0 < rounds.get(0, 0) <= 32 and 0 < rounds.get(1, 0) <= 32,
                'Missing slots were backfilled or stopped the round')
        case.report.update(status='passed', height=height, slot_gaps=gaps, actual_blocks_by_round=rounds,
                           restart_schedule_restored=True, wal_enabled=False)
    except BaseException as error:
        case.report.update(status='failed', error=repr(error))
        raise
    finally:
        case.Stop()
        Json(case.work/'result.json', case.report)


if __name__ == '__main__':
    Main()
