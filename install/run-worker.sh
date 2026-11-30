#!/usr/bin/env bash
set -euo pipefail
umask 077

if (( $# != 2 )); then
    printf 'Usage: bash run-worker.sh RELEASE_DIRECTORY STATE_DIRECTORY\n' >&2
    exit 2
fi

release=$(realpath -e -- "$1")
state=$(realpath -e -- "$2")
worker="$release/bin/mvgp"
fetch="$release/bin/mvgp-fetch"
config="$release/config.json"
market="$state/market"
if [[ ! -x $worker || ! -x $fetch || ! -r $config || ! -d $state ]]; then
    printf 'The worker release or state directory is incomplete.\n' >&2
    exit 1
fi

exec 9>"$state/supervisor.lock"
if ! flock -n 9; then
    printf 'The state directory already has a worker supervisor.\n' >&2
    exit 1
fi
mkdir -p -- "$market"
stage=$(mktemp -d -- "$state/.mvgp-stage.XXXXXXXX")

stopping=0
worker_pid=
task_pid=
active=

request_stop() {
    stopping=1
    if [[ -n $worker_pid ]]; then kill -TERM "$worker_pid" 2>/dev/null || :; fi
    if [[ -n $task_pid ]]; then kill -TERM "$task_pid" 2>/dev/null || :; fi
}

stop_worker() {
    [[ -n $worker_pid ]] || return 0
    if (( ! stopping )); then kill -TERM "$worker_pid" 2>/dev/null || :; fi
    while kill -0 "$worker_pid" 2>/dev/null; do
        wait "$worker_pid" 2>/dev/null || :
    done
    wait "$worker_pid" 2>/dev/null || :
    worker_pid=
}

cleanup() {
    stop_worker
    rm -f -- "$stage/contract.json" "$stage/confirmed-contract.json" "$stage/archive.bin" "$stage/archive.sha256"
    rmdir -- "$stage"
}

trap request_stop TERM INT
trap cleanup EXIT

run_task() {
    local result=0
    (( ! stopping )) || return 1
    "$@" 9>&- &
    task_pid=$!
    if (( stopping )); then kill -TERM "$task_pid" 2>/dev/null || :; fi
    wait "$task_pid" 2>/dev/null || result=$?
    if (( stopping )); then
        wait "$task_pid" 2>/dev/null || :
        result=1
    fi
    task_pid=
    return "$result"
}

cache_archive() {
    local digest=$1 target="$market/$1.bin" actual
    if [[ -f $target && ! -L $target ]] &&
        run_task sha256sum -- "$target" > "$stage/archive.sha256" &&
        read -r actual _ < "$stage/archive.sha256" &&
        [[ $actual == "$digest" ]]; then
        return 0
    fi
    run_task "$fetch" "$config" market "$digest" > "$stage/archive.bin" &&
        mv -Tf -- "$stage/archive.bin" "$target"
}

contract_fields() {
    jq -er '
        def digest: strings | select(test("^[0-9a-f]{64}$"));
        select(.contract.generator == "mvgp") |
        .contract.generation as $generation |
        select($generation == .contract.experiment_manifest.experiment_id) |
        [($generation | strings | select(test("^[0-9a-f]{8}(-[0-9a-f]{4}){3}-[0-9a-f]{12}$"))),
         (.contract.experiment_manifest.manifest_digest | digest),
         (.source.file_sha256 | digest),
         (.contract.final_validation.hourly_sha256 | digest)] |
        select(length == 4) | @tsv
    ' "$1"
}

prepare_contract() {
    local fields current generation manifest minutes signal
    pending=
    run_task "$fetch" "$config" contract > "$stage/contract.json" || return 1
    fields=$(contract_fields "$stage/contract.json") || return 1
    IFS=$'\t' read -r generation manifest minutes signal <<< "$fields"
    local scope="$generation-$manifest"
    [[ $scope != "$active" ]] || return 0
    cache_archive "$minutes" || return 1
    if [[ $signal != "$minutes" ]]; then cache_archive "$signal" || return 1; fi
    run_task "$fetch" "$config" contract > "$stage/confirmed-contract.json" || return 1
    current=$(contract_fields "$stage/confirmed-contract.json") || return 1
    [[ $current == "$fields" ]] || return 1
    (( ! stopping )) || return 1
    pending_state="$state/$scope"
    mkdir -p -- "$pending_state" || return 1
    mv -Tf -- "$stage/confirmed-contract.json" "$pending_state/contract.json" || return 1
    pending_minutes="$market/$minutes.bin"
    pending_signal="$market/$signal.bin"
    pending=$scope
}

while (( ! stopping )); do
    if [[ -n $worker_pid ]] && ! kill -0 "$worker_pid" 2>/dev/null; then
        status=0
        wait "$worker_pid" 2>/dev/null || status=$?
        worker_pid=
        if (( stopping )); then break; fi
        printf 'The native worker exited with status %s.\n' "$status" >&2
        exit 1
    fi
    if ! prepare_contract; then
        if (( ! stopping )); then
            printf 'Could not prepare the active mvGP contract. Retrying in 30 seconds.\n' >&2
        fi
    elif [[ -n $pending ]]; then
        stop_worker
        if (( stopping )); then break; fi
        cd -- "$pending_state"
        printf 'Starting the native worker for %s.\n' "$pending"
        "$worker" "$pending_state/contract.json" "$pending_minutes" "$pending_signal" "$pending_state" "$config" 9>&- &
        worker_pid=$!
        active=$pending
        if (( stopping )); then kill -TERM "$worker_pid" 2>/dev/null || :; fi
    fi
    run_task sleep 30 || :
done
