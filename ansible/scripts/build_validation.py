"""The required checks for the deferred-election release."""
DEFERRED_TESTS = frozenset({'AsyncBlockCorrectness', 'ComputePoolCorrectness',
    'VdfRulesCorrectness', 'WorkRulesCorrectness', 'WorkStateCorrectness', 'WorkDeferredNetwork'})
DEFERRED_TARGETS = ['boost', 'sender', 'evm_sender', 'work_prepare', 'async_block_test',
                    'compute_pool_test', 'vdf_rules_test', 'work_rules_test', 'work_state_test']
FIXED_TESTS = DEFERRED_TESTS | {'StorageCorrectness', 'StorageRecovery', 'FlowCorrectness',
    'WorkFixedStateCorrectness', 'WorkFixedNetwork', 'TransactionRelayCorrectness', 'VdfBlockCorrectness',
    'CommitteeRelayNetwork', 'ChainNetwork', 'ExperimentNetwork', 'SnapshotTrimCorrectness'}
FIXED_TARGETS = DEFERRED_TARGETS + ['storage_test', 'flow_test', 'work_fixed_state_test',
    'transaction_relay_test', 'vdf_block_test', 'snapshot_trim']


def Configure(args):
    profile = getattr(args, 'validation_profile', 'full')
    if profile == 'full':
        return not bool(args.test_regex)
    if profile not in ('deferred-election', 'fixed-slots') or args.test_regex or args.target or args.classroom:
        raise ValueError('Release checks use their fixed test set and runtime targets')
    tests, targets = (FIXED_TESTS, FIXED_TARGETS) if profile == 'fixed-slots' else (DEFERRED_TESTS, DEFERRED_TARGETS)
    args.test_regex = '^(' + '|'.join(sorted(tests)) + ')$'
    args.target = list(targets)
    args.require_test = sorted(set(args.require_test) | tests)
    return True


def CanPackage(proof):
    if proof.get('ok') is not True:
        return False
    if proof.get('complete') is True:
        return True
    profile = proof.get('validation_profile')
    tests, targets = (FIXED_TESTS, FIXED_TARGETS) if profile == 'fixed-slots' else (DEFERRED_TESTS, DEFERRED_TARGETS)
    return (profile in ('deferred-election', 'fixed-slots') and
            proof.get('complete') is False and proof.get('test_count') == len(tests) and
            set(proof.get('tests', [])) == tests and set(targets).issubset(proof.get('targets', [])))
