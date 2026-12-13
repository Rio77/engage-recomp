#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."

: "${ENGAGE_DECK_DEPS:?Set this to the existing Linux dependency build directory}"
: "${ENGAGE_RCLONE:?Set this to an existing Linux x86-64 rclone executable}"
test -d "$ENGAGE_DECK_DEPS"
test -x "$ENGAGE_RCLONE"
command -v cargo >/dev/null
command -v make >/dev/null
"$ENGAGE_RCLONE" version | sed -n '1,3p'

output=build/deck-cloud-test
game="$output/game"
test ! -e "$output/app" || { echo "Test app already staged in $output/app" >&2; exit 1; }
cargo test --locked --manifest-path tools/cloud-save/Cargo.toml --target-dir "$output/rust"
cargo build --release --locked --manifest-path tools/cloud-save/Cargo.toml --target-dir "$output/rust"
gamelib_id=$(PYTHONPATH=tools/linux python3 -c 'import engage_build; print(engage_build.GAMELIB_ID)')
make -j3 B="$game" DEPS="$ENGAGE_DECK_DEPS" SHADERC=-lshaderc_shared GAMELIB_ID="$gamelib_id" \
    EXE="$game/engage-recomp" "$game/engage-recomp"
mkdir "$output/app"
install -m 0755 "$game/engage-recomp" "$output/app/engage-recomp"
install -m 0755 "$output/rust/release/engage-cloud-save" "$output/app/engage-cloud-save"
install -m 0755 "$ENGAGE_RCLONE" "$output/app/rclone"
cp third_party/rclone/LICENSE.txt "$output/app/rclone-LICENSE.txt"
printf '%s\n' "Cloud Save test executables: $output/app"
