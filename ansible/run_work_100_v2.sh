#!/usr/bin/env bash
set -euo pipefail
ROOT=${CHAIN_WORK_ROOT:-/opt/chain-work-group-3000000-20261129}
PROFILE=${CHAIN_WORK_PROFILE:-/opt/chain-continuous32-20261126}
SOURCE="$ROOT/controller-tools"
PYTHON=${CHAIN_WORK_PYTHON:-/opt/chain-vdf/setup/venv/bin/python}
ANSIBLE=${CHAIN_WORK_ANSIBLE:-/opt/chain-vdf/setup/venv/bin/ansible-playbook}
RELEASE=${CHAIN_WORK_RELEASE:-work-group-001}
[[ "$ROOT" == /* && "$ROOT" != / && "$ROOT/" != */../* &&
   "$PROFILE" == /* && "$PROFILE" != / && "$PROFILE/" != */../* ]] || {
    printf 'CHAIN_WORK_ROOT and CHAIN_WORK_PROFILE must be absolute directories below / without .. components.\n' >&2; exit 2;
}
[[ "$RELEASE" =~ ^[A-Za-z0-9_-]{1,60}$ ]] || {
    printf 'CHAIN_WORK_RELEASE must contain 1..60 letters, digits, underscores or hyphens.\n' >&2; exit 2;
}
[[ -x "$PYTHON" ]] || { printf 'Python is not executable: %s\n' "$PYTHON" >&2; exit 2; }
read -r -a RATES <<< "${CHAIN_WORK_RATES:-10000 11000}"
DURATION=${CHAIN_WORK_DURATION:-70}
"$PYTHON" - "$DURATION" "${RATES[@]}" <<'PY'
import math, re, sys
try:
    duration = float(sys.argv[1])
    raw_rates = sys.argv[2:]
    if (not math.isfinite(duration) or not .1 <= duration <= 3600 or
            not 1 <= len(raw_rates) <= 20 or
            any(re.fullmatch(r'[0-9]+', rate) is None for rate in raw_rates)):
        raise ValueError()
    rates = list(map(int, raw_rates))
    if (len(set(rates)) != len(rates) or
            any(not 1 <= rate <= 10000000 or math.ceil(rate * (2 + duration)) > 100000000
                for rate in rates)):
        raise ValueError()
except ValueError:
    raise SystemExit('CHAIN_WORK_RATES requires 1..20 distinct positive integer rates (up to 10000000); CHAIN_WORK_DURATION requires 0.1..3600 seconds; each rate requires at most 100000000 transactions')
PY
MODE=${1:-}
[[ -n "$MODE" ]] || { printf 'Usage: %s {prepare|prepare-history|prepare-snapshot|test} [run-name]\n' "$0" >&2; exit 2; }
RUN=${2:-work100-v2-$(date +%Y%m%d-%H%M%S)}
[[ "$MODE" == prepare || "$MODE" == prepare-history || "$MODE" == prepare-snapshot || "$MODE" == test ]]
[[ "$RUN" =~ ^[A-Za-z0-9_-]{1,60}$ ]]
WORK_PARAMETERS=$("$PYTHON" - "$ROOT/work-parameters.json" <<'PY'
import json, sys
p = json.load(open(sys.argv[1]))
if (p.get('confirmed_by_user') is not True or type(p.get('work_iterations')) is not int
        or p['work_iterations'] != 3000000):
    raise SystemExit('This test series requires the confirmed Work T=3000000')
groups, size = p.get('work_groups', 4), p.get('work_group_size', 16)
election = p.get('work_election_version', 2)
if (type(groups) is not int or not 1 <= groups <= 32 or
        type(size) is not int or not 1 <= size <= 64 or groups * size > 256):
    raise SystemExit('Work requires 1..32 groups, 1..64 rounds per group and at most 256 sampled rounds')
if type(election) is not int or election not in (1, 2):
    raise SystemExit('Unsupported Work election version')
print(p['work_iterations'], groups, size, election)
PY
)
read -r WORK_ITERATIONS WORK_GROUPS WORK_GROUP_SIZE WORK_ELECTION_VERSION <<< "$WORK_PARAMETERS"
export PYTHONDONTWRITEBYTECODE=1 ANSIBLE_CONFIG="$SOURCE/ansible/ansible.cfg"
COMMON=(--plan "$PROFILE/plan.json" --dataset "$PROFILE/dataset/transactions.bin"
    --dataset-genesis "$PROFILE/dataset/transactions.bin.genesis.json"
    --dataset-manifest "$PROFILE/dataset.json" --node-settings "$ROOT/node-settings.json"
    --work-election --work-proof-version 2 --work-iterations "$WORK_ITERATIONS" --work-groups "$WORK_GROUPS" --work-group-size "$WORK_GROUP_SIZE"
    --work-election-version "$WORK_ELECTION_VERSION"
    --rates "${RATES[@]}" --duration "$DURATION" --warmup 2 --drain-seconds 5 --wallets 1024
    --readiness-timeout 180 --consensus-timeout 180)
"$PYTHON" -c 'import json,sys; p=json.load(open(sys.argv[1])); assert len(p["nodes"])==100 and len({n["id"] for n in p["nodes"]})==100 and len(p["injectors"])==4' "$PROFILE/plan.json"
if [[ "$MODE" == prepare ]]; then
    exec "$PYTHON" -B "$SOURCE/ansible/scripts/cluster_quick.py" prepare "${COMMON[@]}" --output "$ROOT/prepared/$RUN"
fi
HISTORY="$ROOT/history-v2-001"
SNAPSHOT="$HISTORY/snapshot.json"
if [[ -f "$SNAPSHOT" ]]; then
    "$PYTHON" - "$SNAPSHOT" "$WORK_ITERATIONS" "$WORK_GROUPS" "$WORK_GROUP_SIZE" "$WORK_ELECTION_VERSION" <<'PY'
import json, pathlib, sys
snapshot = json.loads(pathlib.Path(sys.argv[1]).read_text())
genesis = json.loads(pathlib.Path(snapshot['genesis']).read_text())
vdf = genesis['vdf']
expected = tuple(map(int, sys.argv[2:5]))
if (vdf['work_iterations'], vdf.get('work_groups', 4), vdf.get('work_group_size', 8)) != expected:
    raise SystemExit('Snapshot Work parameters differ from work-parameters.json; prepare a matching chain first')
if (snapshot.get('work_groups', 4), snapshot.get('work_group_size', 8)) != expected[1:]:
    raise SystemExit('Snapshot Work group parameters differ from its genesis')
if vdf.get('work_election_version', 1) != int(sys.argv[5]):
    raise SystemExit('Snapshot election version differs from work-parameters.json; prepare a matching chain first')
PY
fi
if [[ "$MODE" == prepare-snapshot ]]; then
    [[ -f "$SNAPSHOT" ]]
    "$PYTHON" -c 'import json,sys; assert json.load(open(sys.argv[1]))["proof_version"]==2' "$SNAPSHOT"
    exec "$PYTHON" -B "$SOURCE/ansible/scripts/cluster_quick.py" prepare "${COMMON[@]}" \
        --work-snapshot "$SNAPSHOT" --output "$ROOT/prepared/$RUN"
fi
[[ -f "$ROOT/build-completed.json" && -f "$ROOT/package.json" ]]
"$PYTHON" -c 'import json,sys; assert json.load(open(sys.argv[1])).get("ok") is True' "$ROOT/build-completed.json"
SHA=$("$PYTHON" -c 'import json,sys; print(json.load(open(sys.argv[1]))["sha256"])' "$ROOT/package.json")
PACKAGE="$ROOT/$RELEASE.tar.gz"
exec 9>"$ROOT/series.lock"
flock -n 9
"$PYTHON" -B "$SOURCE/ansible/scripts/stage_release.py" --archive "$PACKAGE" \
    --release-root "$ROOT/controller" --release-id "$RELEASE" --sha256 "$SHA"
export LD_LIBRARY_PATH="$ROOT/controller/$RELEASE/lib"
if [[ "$MODE" == prepare-history ]]; then
    [[ -n ${2:-} ]] || { printf 'Pass the original prepared run name.\n' >&2; exit 2; }
    PREPARED="$ROOT/prepared/$RUN"
    [[ -f "$PREPARED/genesis.json" && ! -e "$SNAPSHOT" ]]
    "$PYTHON" - "$PREPARED/genesis.json" "$WORK_ITERATIONS" "$WORK_GROUPS" "$WORK_GROUP_SIZE" "$WORK_ELECTION_VERSION" <<'PY'
import json, sys
vdf = json.load(open(sys.argv[1]))['vdf']
assert vdf['work_proof_version'] == 2
if (vdf['work_iterations'], vdf.get('work_groups', 4), vdf.get('work_group_size', 8)) != tuple(map(int, sys.argv[2:5])):
    raise SystemExit('Prepared genesis Work parameters differ from work-parameters.json')
if vdf.get('work_election_version', 1) != int(sys.argv[5]):
    raise SystemExit('Prepared genesis election version differs from work-parameters.json')
PY
    if [[ ! -f "$HISTORY/history.json" ]]; then
        "$PYTHON" -B "$SOURCE/ansible/scripts/work_history_prepare.py" \
            --bin "$ROOT/controller/$RELEASE/bin/boost" --prepared "$PREPARED" --output "$HISTORY"
    fi
    "$PYTHON" - "$HISTORY/history.json" "$PREPARED" <<'PY'
import json, pathlib, sys
h = json.load(open(sys.argv[1])); p = pathlib.Path(sys.argv[2])
assert h["proof_version"] == 2
assert pathlib.Path(h["genesis"]).read_bytes() == (p/"genesis.json").read_bytes()
assert h["identity_files"] == json.load(open(p/"variables.json"))["chain_cluster_identity_files"]
PY
    RESULT="$HISTORY/work-result-$(date +%Y%m%d-%H%M%S).json"
    (set -o noclobber; "$ROOT/controller/$RELEASE/bin/work_prepare" \
        --anchors "$HISTORY/anchors.json" --identities "$PREPARED/identities.json" \
        --out "$HISTORY/work-cache" --threads 2 > "$RESULT")
    CHECK="$ROOT/prepared/checked-$(date +%Y%m%d-%H%M%S)"
    "$PYTHON" -B "$SOURCE/ansible/scripts/cluster_quick.py" prepare "${COMMON[@]}" \
        --work-snapshot "$HISTORY/history.json" --output "$CHECK"
    "$PYTHON" - "$HISTORY/history.json" "$SNAPSHOT" "$RESULT" <<'PY'
import json, pathlib, sys
history = pathlib.Path(sys.argv[1]); result = json.load(open(sys.argv[3]))
assert result["proof_version"] == 2
genesis = json.load(open(json.load(open(history))["genesis"]))["vdf"]
assert (result.get("work_groups", 4), result.get("work_group_size", 8)) == (genesis.get("work_groups", 4), genesis.get("work_group_size", 8))
with open(sys.argv[2], "xb") as target:
    target.write(history.read_bytes())
PY
    printf 'Prepared snapshot: %s\n' "$SNAPSHOT"
    exit 0
fi
[[ -f "$SNAPSHOT" ]] || { printf 'Prepared Work snapshot is missing: %s\n' "$SNAPSHOT" >&2; exit 1; }
"$PYTHON" -c 'import json,sys; assert json.load(open(sys.argv[1]))["proof_version"]==2' "$SNAPSHOT"
[[ -x "$ANSIBLE" && -f "$PROFILE/connection-env.json" && -f "$PROFILE/sync-clock.sh" ]] || {
    printf 'Ansible or cluster connection files are missing.\n' >&2; exit 2;
}
if [[ -z ${CHAIN_SSH_PASSWORD:-} ]]; then
    read -r -s -p 'SSH root password: ' CHAIN_SSH_PASSWORD
    printf '\n'
fi
[[ -n "$CHAIN_SSH_PASSWORD" ]]
export CHAIN_SSH_PASSWORD
bash "$PROFILE/sync-clock.sh"
exec "$PYTHON" -B "$SOURCE/ansible/scripts/cluster_quick.py" test "${COMMON[@]}" \
    --work-snapshot "$SNAPSHOT" --release-id "$RELEASE" --package "$PACKAGE" --package-sha256 "$SHA" \
    --sender "$ROOT/controller/$RELEASE/bin/sender" \
    --extra-vars-file "$PROFILE/connection-env.json" --ansible-playbook "$ANSIBLE" \
    --python /usr/bin/python3 --forks 32 --query-workers 32 --batch 128 \
    --early-stop-start-seconds 5 --early-stop-window-seconds 5 --early-stop-windows 2 \
    --output "$ROOT/results/$RUN"
