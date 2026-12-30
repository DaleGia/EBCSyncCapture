#!/usr/bin/env bash
set -euo pipefail

if [[ $# != 6 ]]; then
    echo "usage: $0 APP_BINARY OPENEB_PREFIX QT_PLUGIN_DIR APPIMAGETOOL TYPE2_RUNTIME OUTPUT.AppImage" >&2
    exit 2
fi
[[ $(uname -m) == x86_64 ]] || { echo "Packaging requires x86-64" >&2; exit 2; }
app=$(realpath -e -- "$1")
sdk=$(realpath -e -- "$2")
qt_plugins=$(realpath -e -- "$3")
tool=$(realpath -e -- "$4")
runtime=$(realpath -e -- "$5")
output=$(realpath -m -- "$6")
if [[ -e $output || -L $output ]]; then
    echo "Output already exists at $output" >&2
    exit 2
fi
repo=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
stage="$tmp/EBCSyncCapture.AppDir"
hal="$sdk/lib/metavision/hal/plugins"
bundled_hal="$stage/usr/lib/metavision/hal/plugins"
mkdir -p "$stage/usr/bin" "$stage/usr/plugins/platforms" "$bundled_hal" "$stage/usr/share/ebcsynccapture"
install -m755 "$app" "$stage/usr/bin/EBCSyncCapture"
install -m755 "$repo/packaging/appimage/AppRun" "$stage/"
install -m644 "$repo/packaging/appimage/"ebcsynccapture.{desktop,png} "$stage/"
licenses="$stage/usr/share/ebcsynccapture/licenses"
mkdir -p "$licenses"
install -m644 "$repo/LICENSE" "$licenses/EBCSyncCapture"
install -m644 "$sdk/share/metavision/licensing/LICENSE_OPEN" "$licenses/OpenEB"
runtime_dir=$(dirname "$runtime")
if [[ -f "$runtime_dir/runtime-source-provenance.tsv" ]]; then
    (cd "$runtime_dir" && sha256sum --check runtime-SHA256SUMS)
    install -m644 "$runtime_dir"/licenses/AppImage-* "$licenses/"
    install -m644 "$runtime_dir/runtime-source-provenance.tsv" \
        "$stage/usr/share/ebcsynccapture/"
fi
install -m644 "$qt_plugins/platforms/"libq{offscreen,xcb}.so "$stage/usr/plugins/platforms/"
install -m644 "$hal/"lib{hal_plugin_prophesee,metavision_psee_hw_layer}.so "$bundled_hal/"
export LD_LIBRARY_PATH="$sdk/lib:$hal${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"

# Bundle the dynamic closure of the application and the plugins loaded by name.
# The host supplies the loader, C/C++ runtimes and the graphics driver stack.
dependencies="$tmp/dependencies"
for entry in "$app" "$stage/usr/plugins/platforms/"*.so "$bundled_hal/"*.so; do
    LC_ALL=C ldd "$entry" > "$tmp/ldd"
    if grep -q '=> not found' "$tmp/ldd"; then
        cat "$tmp/ldd" >&2
        exit 1
    fi
    awk '$2 == "=>" && $3 ~ /^\// {print $1, $3}' "$tmp/ldd" >> "$dependencies"
done
inventory="$stage/usr/share/ebcsynccapture/runtime-inventory.txt"
manifest="$stage/usr/share/ebcsynccapture/source-provenance.tsv"
printf 'file\torigin\tbinary_package\tbinary_version\tsource_package\tsource_version\n' > "$manifest"

record_source() {
    local installed_path="$1" input_path="$2" resolved package candidate aliases binary
    resolved=$(realpath -e "$input_path")
    if [[ $resolved == "$sdk/"* ]]; then
        printf '%s\topeneb\t-\t-\t-\t-\n' "$installed_path" >> "$manifest"
        return
    fi

    # Merged /usr paths can differ from the path recorded in the deb.
    aliases=("$input_path" "$resolved")
    for candidate in "$input_path" "$resolved"; do
        case "$candidate" in
            /usr/lib/*) aliases+=("${candidate#/usr}") ;;
            /lib/*) aliases+=("/usr$candidate") ;;
        esac
    done
    for candidate in "${aliases[@]}"; do
        package=$(dpkg-query --search "$candidate" 2>/dev/null |
            awk -F ': ' 'NR == 1 && NF == 2 {print $1}' || true)
        if [[ -z $package ]]; then continue; fi
        if binary=$(dpkg-query -W -f='${binary:Package}\t${Version}\t${source:Package}\t${source:Version}' "$package" 2>/dev/null); then
            printf '%s\tubuntu\t%s\n' "$installed_path" "$binary" >> "$manifest"
            local notice="/usr/share/doc/${package%:*}/copyright"
            if [[ -r $notice ]]; then install -m644 "$notice" "$licenses/${package%:*}"; fi
            return
        fi
    done
    printf '%s\tunresolved\t-\t-\t-\t-\n' "$installed_path" >> "$manifest"
}

printf 'usr/bin/EBCSyncCapture\tebcsynccapture\t-\t-\t-\t-\n' >> "$manifest"
for plugin in libqoffscreen.so libqxcb.so; do
    record_source "usr/plugins/platforms/$plugin" "$qt_plugins/platforms/$plugin"
done
for plugin in libhal_plugin_prophesee.so libmetavision_psee_hw_layer.so; do
    record_source "usr/lib/metavision/hal/plugins/$plugin" "$hal/$plugin"
done

while read -r soname path; do
    case "$soname" in
        libc.so.*|libm.so.*|libmvec.so.*|libdl.so.*|librt.so.*|libpthread.so.*|libresolv.so.*|\
        libutil.so.*|libgcc_s.so.*|libstdc++.so.*|ld-linux-x86-64.so.*|\
        libGL*.so.*|libEGL*.so.*|libdrm*.so.*|libgbm.so.*)
            printf 'host %s\n' "$soname" >> "$inventory"
            continue ;;
        *ueye*|*ids_evs*)
            echo "Unexpected IDS binary in dependency closure: $soname" >&2
            exit 1 ;;
    esac
    bundled="$stage/usr/lib/$soname"
    if [[ -e $bundled ]]; then
        if ! cmp -s "$path" "$bundled"; then
            echo "Conflicting libraries resolve to $soname" >&2
            exit 1
        fi
        continue
    fi
    install -m644 "$path" "$bundled"
    record_source "usr/lib/$soname" "$path"
    printf 'bundle %s\n' "$soname" >> "$inventory"
done < <(sort -u "$dependencies")
printf '%s\n' 'bundle libqoffscreen.so' 'bundle libqxcb.so' \
    'bundle libhal_plugin_prophesee.so' 'bundle libmetavision_psee_hw_layer.so' >> "$inventory"

# Source files in an AppDir are read-only at runtime. Use stable timestamps for
# the filesystem image when the Release application was built reproducibly.
if [[ -z ${SOURCE_DATE_EPOCH:-} ]]; then
    SOURCE_DATE_EPOCH=$(git -C "$repo" log -1 --format=%ct)
fi
if [[ ! $SOURCE_DATE_EPOCH =~ ^[0-9]+$ ]]; then
    echo "SOURCE_DATE_EPOCH must be a Unix timestamp in seconds" >&2
    exit 2
fi
export SOURCE_DATE_EPOCH
export ARCH=x86_64 APPIMAGE_EXTRACT_AND_RUN=1
export LC_ALL=C TZ=UTC
# Package layout and timestamps are independent of the staging directory.
sort -o "$inventory" -u "$inventory"
find "$stage" -exec touch -h -d "@$SOURCE_DATE_EPOCH" {} +
"$tool" --no-appstream --runtime-file "$runtime" \
    --mksquashfs-opt -processors --mksquashfs-opt 1 "$stage" "$tmp/EBCSyncCapture.AppImage"
install -m755 -- "$tmp/EBCSyncCapture.AppImage" "$output"
