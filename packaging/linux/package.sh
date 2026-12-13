#!/usr/bin/env bash
set -euo pipefail

repo_dir=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd -P)
if [[ $(uname -s) != Linux ]]; then
    echo "Build this package on Linux or WSL." >&2
    exit 1
fi

bundle_stage=$(mktemp -d "${TMPDIR:-/tmp}/opennote-package.XXXXXX")
trap 'rm -rf -- "$bundle_stage"' EXIT
bundle="$bundle_stage/opennote"
install -d "$bundle/libexec" "$bundle/resources/icons" "$bundle/packaging/linux" "$bundle/licenses" "$bundle/web"
install -m 0755 "$repo_dir/OpenNoteServer" "$bundle/OpenNoteServer"
install -m 0755 "$repo_dir/OpenNoteClient" "$bundle/libexec/OpenNoteClient"
install -m 0755 "$repo_dir/packaging/linux/launch-client.sh" "$bundle/OpenNoteClient"
install -m 0644 "$repo_dir/resources/icons/upload_icon.png" "$bundle/resources/icons/"
install -m 0644 "$repo_dir/packaging/linux/opennote.service" "$repo_dir/packaging/linux/server.json" \
    "$repo_dir/packaging/linux/README.md" "$bundle/packaging/linux/"
install -m 0644 "$repo_dir/README.md" "$bundle/README.md"
install -m 0644 "$repo_dir/web/gateway.py" "$repo_dir/web/index.html" "$repo_dir/web/app.css" \
    "$repo_dir/web/app.js" "$repo_dir/web/example.json" "$bundle/web/"
install -m 0644 "$repo_dir/imgui/LICENSE.txt" "$bundle/licenses/Dear-ImGui.txt"
awk '/^ALTERNATIVE A - MIT License/{notice=1} /^-----/{if (notice) exit} notice' \
    "$repo_dir/third_party/stb_image.h" > "$bundle/licenses/stb_image.txt"
if [[ -f "$repo_dir/LICENSE" ]]; then
    install -m 0644 "$repo_dir/LICENSE" "$bundle/LICENSE"
fi

install -d "$repo_dir/build"
archive="opennote-linux-$(uname -m).tar.gz"
tar -C "$bundle_stage" -czf "$bundle_stage/$archive" opennote
install -m 0644 "$bundle_stage/$archive" "$repo_dir/build/$archive"
echo "Package saved to $repo_dir/build/$archive"
