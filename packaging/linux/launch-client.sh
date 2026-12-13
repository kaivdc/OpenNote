#!/usr/bin/env bash
set -euo pipefail

bundle_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd -P)
config_dir=${OPENNOTE_CONFIG_DIR:-${XDG_CONFIG_HOME:-"$HOME/.config"}/opennote}
mkdir -p -- "$config_dir"
OPENNOTE_CONFIG_DIR=$(CDPATH= cd -- "$config_dir" && pwd -P)
export OPENNOTE_CONFIG_DIR

cd -- "$bundle_dir"
exec "$bundle_dir/libexec/OpenNoteClient" "$@"
