#!/usr/bin/env bash
set -euo pipefail
umask 077

usage() {
    printf '%s\n' \
        'Usage: sudo bash install/install.sh center INPUTS LISTEN_IPV4 ID TOKEN_FILE [ID TOKEN_FILE ...]' \
        '       sudo bash install/install.sh worker CENTER_IPV4 ID TOKEN_FILE [COMPUTE_LIMIT_PCT] [--cuda]' >&2
    exit 2
}

die() {
    printf '%s\n' "$1" >&2
    exit 1
}

[[ $# -gt 0 ]] || usage
role=$1
shift
case "$role" in
    center) (( $# >= 4 && $# <= 10 && $# % 2 == 0 )) || usage ;;
    worker)
        targets=(all)
        if [[ ${!#} == --cuda ]]; then
            targets+=(cuda)
            set -- "${@:1:$(($# - 1))}"
        fi
        (( $# == 3 || $# == 4 )) || usage
        ;;
    *) usage ;;
esac
(( EUID == 0 )) || die 'The installer requires root.'

source_root=$(cd -- "$(dirname -- "$0")/.." && pwd -P)
account="mvgp-$role"
prefix="/opt/mvgp/$role"
state="/var/lib/$account"
unit="$account.service"

if ! getent passwd "$account" >/dev/null; then
    useradd --system --user-group --no-create-home --home-dir "$state" --shell /usr/sbin/nologin "$account"
fi
install -d -m 0755 "$prefix"
install -d -m 0700 -o "$account" -g "$account" "$state"
exec 9>"$prefix/install.lock"
flock -x 9
stage=$(mktemp -d -- "$prefix/release.XXXXXXXX")
chmod 0750 "$stage"
chgrp "$account" "$stage"
next="$prefix/.current.${stage##*.}"
cleanup() {
    rm -f -- "$next"
    if [[ -n $stage ]]; then rm -rf -- "$stage"; fi
}
trap cleanup EXIT

token() {
    local file=$1 target=$2 value
    [[ -f $file && -r $file ]] || die "Unreadable token: $file"
    value=$(<"$file")
    [[ $value =~ ^[0-9a-f]{64}$ ]] || die "Expected a 64-character lowercase hex token: $file"
    printf '%s\n' "$value" > "$target"
}

digest() {
    jq -er "$1 | strings | select(test(\"^[0-9a-f]{64}$\"))" "$2"
}

if [[ $role == center ]]; then
    inputs=$(realpath -e -- "$1")
    listen=$2
    shift 2
    contract="$inputs/contract.json"
    [[ $(jq -er '.contract.generator' "$contract") == mvgp ]] || die 'Expected an mvGP contract.'
    minutes=$(digest '.source.file_sha256' "$contract")
    signal=$(digest '.contract.final_validation.hourly_sha256' "$contract")
    install -d -m 0750 -g "$account" "$stage/market" "$stage/tokens"
    install -m 0640 -g "$account" "$contract" "$stage/contract.json"
    archive() {
        local hash=$1
        install -m 0640 -g "$account" "$inputs/$hash.bin" "$stage/market/$hash.bin"
    }
    archive "$minutes"
    if [[ $signal != "$minutes" ]]; then archive "$signal"; fi
    workers='{}'
    while (( $# )); do
        id=$1
        [[ $id =~ ^[1-4]$ && ! -e $stage/tokens/$id ]] || die 'Each worker ID must be unique and between 1 and 4.'
        token "$2" "$stage/tokens/$id"
        for existing in "$stage"/tokens/*; do
            if [[ $existing != "$stage/tokens/$id" ]] && cmp -s -- "$existing" "$stage/tokens/$id"; then
                die 'Each worker must have its own token.'
            fi
        done
        workers=$(jq -c --arg id "$id" --arg path "$stage/tokens/$id" '. + {($id): $path}' <<< "$workers")
        shift 2
    done
    jq -n --arg listen "$listen" --arg root "$stage" --arg state "$state" --argjson workers "$workers" \
        '{listen: $listen, rpc_port: 8667, hints_port: 8666, contract: ($root + "/contract.json"),
          market_dir: ($root + "/market"), state_dir: $state, workers: $workers}' > "$stage/config.json"
    make -C "$source_root/center"
    install -m 0755 "$source_root/center/mvgp-center" "$stage/"
else
    center=$1
    id=$2
    limit=${4:-100}
    [[ $id =~ ^[1-4]$ ]] || die 'The worker ID must be between 1 and 4.'
    [[ $limit =~ ^([1-9][0-9]?|100)$ ]] || die 'The compute limit must be an integer between 1 and 100.'
    token "$3" "$stage/worker.token"
    jq -n --arg center "$center" --arg id "$id" --arg token "$stage/worker.token" --argjson limit "$limit" \
        '{center_host: $center, center_port: 8667, hints_port: 8666, worker_id: $id,
          token_file: $token, compute_limit_pct: $limit}' > "$stage/config.json"
    make -C "$source_root/worker" BUILD_DIR="$stage/build" "${targets[@]}"
    install -d -m 0755 "$stage/bin"
    install -m 0755 "$stage/build/mvgp" "$stage/build/mvgp-fetch" "$stage/bin/"
    if [[ ${#targets[@]} == 2 ]]; then
        install -m 0755 "$stage/build/mvgp-cuda.so" "$stage/bin/"
    fi
    rm -rf -- "$stage/build"
    chgrp "$account" "$stage/config.json" "$stage/worker.token"
    chmod 0640 "$stage/config.json" "$stage/worker.token"
    fetch=(runuser -u "$account" -- "$stage/bin/mvgp-fetch" "$stage/config.json")
    "${fetch[@]}" contract > "$stage/contract.json"
    generation=$(jq -er '.contract.generation | strings | select(test("^[0-9a-f]{8}(-[0-9a-f]{4}){3}-[0-9a-f]{12}$"))' "$stage/contract.json")
    manifest=$(digest '.contract.experiment_manifest.manifest_digest' "$stage/contract.json")
    run_state="$state/$generation-$manifest"
    install -d -m 0700 -o "$account" -g "$account" "$run_state"
    ln -s -- "$run_state" "$stage/state"
    minutes=$(digest '.source.file_sha256' "$stage/contract.json")
    signal=$(digest '.contract.final_validation.hourly_sha256' "$stage/contract.json")
    "${fetch[@]}" market "$minutes" > "$stage/minutes.bin"
    if [[ $signal == "$minutes" ]]; then
        ln -- "$stage/minutes.bin" "$stage/signal.bin"
    else
        "${fetch[@]}" market "$signal" > "$stage/signal.bin"
    fi
    printf '[Service]\n' > "$stage/compute.conf"
    if (( limit < 100 )); then
        processors=$(getconf _NPROCESSORS_ONLN)
        printf 'CPUQuota=%d%%\n' "$((processors * limit))" >> "$stage/compute.conf"
    fi
fi

find "$stage" -type f ! -perm /111 -exec chgrp "$account" {} + -exec chmod 0640 {} +
if [[ $role == center ]]; then
    runuser -u "$account" -- "$stage/mvgp-center" prepare "$stage/config.json"
else
    install -d -m 0755 "/etc/systemd/system/$unit.d"
    ln -sfn -- "$prefix/current/compute.conf" "/etc/systemd/system/$unit.d/compute.conf"
fi
install -m 0644 "$source_root/install/$unit" "/etc/systemd/system/$unit"
previous=$(readlink -- "$prefix/current" || true)
if [[ -n $previous ]]; then systemctl stop "$unit"; fi
ln -s -- "$stage" "$next"
mv -Tf -- "$next" "$prefix/current"
if ! systemctl daemon-reload || ! systemctl enable --now "$unit"; then
    if [[ -n $previous ]]; then
        ln -s -- "$previous" "$next"
        mv -Tf -- "$next" "$prefix/current"
        systemctl daemon-reload
        systemctl start "$unit"
    else
        rm -- "$prefix/current"
    fi
    die "Could not start $unit."
fi
stage=
printf 'Installed %s\n' "$unit"
