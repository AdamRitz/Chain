"""The required checks for the deferred-election release."""
DEFERRED_TESTS = frozenset({'AsyncBlockCorrectness', 'ComputePoolCorrectness',
    'VdfRulesCorrectness', 'WorkRulesCorrectness', 'WorkStateCorrectness', 'WorkDeferredNetwork'})
DEFERRED_TARGETS = ['boost', 'sender', 'evm_sender', 'work_prepare', 'async_block_test',
                    'compute_pool_test', 'vdf_rules_test', 'work_rules_test', 'work_state_test']


def Configure(args):
    profile = getattr(args, 'validation_profile', 'full')
    if profile == 'full':
        return not bool(args.test_regex)
    if profile != 'deferred-election' or args.test_regex or args.target or args.classroom:
        raise ValueError('Deferred election checks use their fixed test set and runtime targets')
    args.test_regex = '^(' + '|'.join(sorted(DEFERRED_TESTS)) + ')$'
    args.target = list(DEFERRED_TARGETS)
    args.require_test = sorted(set(args.require_test) | DEFERRED_TESTS)
    return True


def CanPackage(proof):
    if proof.get('ok') is not True:
        return False
    if proof.get('complete') is True:
        return True
    return (proof.get('validation_profile') == 'deferred-election' and
            proof.get('complete') is False and proof.get('test_count') == len(DEFERRED_TESTS) and
            set(proof.get('tests', [])) == DEFERRED_TESTS and
            set(DEFERRED_TARGETS).issubset(proof.get('targets', [])))
