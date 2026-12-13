#!/usr/bin/env bash
set -euo pipefail
shopt -s nullglob

if [[ ${MSYSTEM:-} != UCRT64 ]]; then
    echo "Run the Windows packager from an MSYS2 UCRT64 shell." >&2
    exit 1
fi

repo_dir=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd -P)
build_dir=$(CDPATH= cd -- "${1:-$repo_dir/build/windows}" && pwd -P)
stage=$(mktemp -d "$build_dir/.opennote-stage.XXXXXX")
cleanup() {
    if [[ $(realpath -- "$stage") == "$build_dir"/.opennote-stage.* ]]; then
        rm -rf -- "$stage"
    fi
}
trap cleanup EXIT

bundle="$stage/opennote"
cmake --install "$(cygpath -m "$build_dir")" --config Release --strip --prefix "$(cygpath -m "$bundle")"
cmake "-Druntime=$(cygpath -m /ucrt64/bin)" "-Dbundle=$(cygpath -m "$bundle")" \
    -P "$(cygpath -m "$repo_dir/packaging/windows/collect-runtime.cmake")"

install -d "$bundle/licenses"
install -m 0644 "$repo_dir/packaging/windows/README.txt" "$bundle/README.txt"
install -m 0644 "$repo_dir/packaging/windows/Start-OpenNote-Server.cmd" "$bundle/"
install -m 0644 "$repo_dir/imgui/LICENSE.txt" "$bundle/licenses/Dear-ImGui.txt"
awk '/^ALTERNATIVE A - MIT License/{notice=1} /^-----/{if (notice) exit} notice' \
    "$repo_dir/third_party/stb_image.h" > "$bundle/licenses/stb_image.txt"
if [[ -f "$repo_dir/LICENSE" ]]; then
    install -m 0644 "$repo_dir/LICENSE" "$bundle/LICENSE"
fi

copy_package_licenses() {
    local package=$1 file destination="$bundle/licenses/$1"
    [[ ! -d "$destination" ]] || return 0
    install -d "$destination"
    while IFS= read -r file; do
        if [[ "$file" == /ucrt64/share/licenses/* && -f "$file" ]]; then
            install -m 0644 "$file" "$destination/"
        fi
    done < <(pacman -Qlq "$package")
    if [[ -z $(ls -A "$destination") ]]; then
        echo "No license files found for $package" >&2
        exit 1
    fi
    pacman -Q "$package" >> "$bundle/licenses/components.txt"
    printf 'https://packages.msys2.org/package/%s\n\n' "$package" >> "$bundle/licenses/components.txt"
}

for dll in "$bundle/"*.dll; do
    copy_package_licenses "$(pacman -Qoq "/ucrt64/bin/${dll##*/}")"
done
copy_package_licenses mingw-w64-ucrt-x86_64-gcc
copy_package_licenses mingw-w64-ucrt-x86_64-nlohmann-json

archive=opennote-windows-x64.zip
(
    cd -- "$stage"
    cmake -E tar cf "$archive" --format=zip -- opennote
    sha256sum "$archive" > "$archive.sha256"
)
mv -f -- "$stage/$archive" "$stage/$archive.sha256" "$build_dir/"
printf 'Windows package saved to %s/%s\n' "$build_dir" "$archive"
