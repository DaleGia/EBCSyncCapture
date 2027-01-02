#!/usr/bin/env bash
# Build the embedded type 2 runtime with attributable static libraries on Jammy.
set -euo pipefail
export LC_ALL=C TZ=UTC CC=gcc

if [[ $# != 1 ]]; then
    echo "usage: $0 NEW_OUTPUT_DIRECTORY" >&2
    exit 2
fi
# Jammy is the oldest host used to validate the complete image.
source /etc/os-release
[[ $ID == ubuntu && $VERSION_ID == 22.04 && $(uname -m) == x86_64 ]] || {
    echo "Build the AppImage runtime on Ubuntu 22.04 x86-64" >&2
    exit 2
}
output=$(realpath -m -- "$1")
if [[ -e $output || -L $output ]]; then
    echo "Output already exists at $output" >&2
    exit 2
fi
mkdir -p -- "$(dirname "$output")"
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
cd "$work"

revision=dd6cebedcbddde9c82f89b011e8e1d40b6e43868
runtime_source="type2-runtime-$revision"
curl -fsSL --retry 3 -o AppImage-runtime-source.tar.gz \
    "https://codeload.github.com/AppImage/type2-runtime/tar.gz/$revision"
curl -fsSL --retry 3 -o fuse-3.15.0.tar.xz \
    https://github.com/libfuse/libfuse/releases/download/fuse-3.15.0/fuse-3.15.0.tar.xz
curl -fsSL --retry 3 -o squashfuse-0.5.2.tar.gz \
    https://codeload.github.com/vasi/squashfuse/tar.gz/refs/tags/0.5.2
sha256sum --check <<'SUMS'
f5fec23be76e50e2445ed2d018bac49b367490fc483c62c4637e99ec705d27ba  AppImage-runtime-source.tar.gz
70589cfd5e1cff7ccd6ac91c86c01be340b227285c5e200baa284e401eea2ca0  fuse-3.15.0.tar.xz
db0238c5981dabbd80ee09ae15387f390091668ca060a7bc38047912491443d3  squashfuse-0.5.2.tar.gz
SUMS
for archive in *.tar.*; do
    tar --no-same-owner -xf "$archive"
done

prefix="$work/static"
(
    cd fuse-3.15.0
    patch -p1 < "../$runtime_source/patches/libfuse/mount.c.diff"
    meson setup build --prefix="$prefix" --libdir=lib --default-library=static \
        -Dutils=false -Dexamples=false -Dtests=false -Duseroot=false -Ddisable-libc-symbol-version=true \
        "-Dc_args=-ffunction-sections -fdata-sections -Os"
    ninja -C build -j2 install
)
(
    cd squashfuse-0.5.2
    ./autogen.sh
    PKG_CONFIG_LIBDIR="$prefix/lib/pkgconfig" CFLAGS="-ffunction-sections -fdata-sections -Os" \
        LDFLAGS="-static -L$prefix/lib" ./configure --prefix="$prefix" --disable-shared \
        --without-xz --without-lzo --without-lz4
    make -j2
    make install
)

licenses="$work/licenses"
mkdir "$licenses"
install -m644 "$runtime_source/LICENSE" "$licenses/AppImage-type2-runtime"
install -m644 fuse-3.15.0/LGPL2.txt "$licenses/AppImage-libfuse"
install -m644 squashfuse-0.5.2/LICENSE "$licenses/AppImage-squashfuse"
(
    cd "$runtime_source/src/runtime"
    mkdir -p "$prefix/include/squashfuse"
    install -m644 "$work"/squashfuse-0.5.2/*.h "$prefix/include/squashfuse/"
    # The upstream notice describes its Alpine build. Point this build to
    # glibc and include the matching Ubuntu notices from the link inputs.
    sed -i 's/musl libc/GNU C Library/; s@https://git.musl-libc.org/cgit/musl/tree/COPYRIGHT@https://www.gnu.org/software/libc/@' runtime.c
    gcc -c -std=gnu99 -Os -D_FILE_OFFSET_BITS=64 "-DGIT_COMMIT=\"$revision-ubuntu\"" \
        -ffunction-sections -fdata-sections -fPIE -I"$prefix/include" -I"$prefix/include/fuse3" runtime.c -o runtime.o
    gcc -static-pie -T data_sections.ld -Wl,--gc-sections,-Map,runtime.link.map runtime.o \
        -L"$prefix/lib" -lsquashfuse -lsquashfuse_ll -lzstd -lz -lfuse3 -o runtime-x86_64
    strip --strip-debug --strip-unneeded runtime-x86_64
    printf 'AI\002' | dd of=runtime-x86_64 bs=1 count=3 seek=8 conv=notrunc status=none
    ./runtime-x86_64 --appimage-version
    if readelf -lW runtime-x86_64 | grep -w INTERP ||
       readelf -dW runtime-x86_64 | grep -w NEEDED; then
        echo "AppImage runtime unexpectedly links a shared library" >&2
        exit 1
    fi
    cp runtime-x86_64 runtime.o runtime.link.map "$work/"
)

manifest="$work/runtime-source-provenance.tsv"
printf 'file\torigin\tbinary_package\tbinary_version\tsource_package\tsource_version\n' > "$manifest"
while read -r input; do
    case "$input" in
        runtime.o)
            printf 'runtime.o\ttype2-runtime\t-\t-\t-\t%s\n' "$revision" >> "$manifest"
            continue ;;
        "$prefix/lib/libfuse3.a")
            printf 'libfuse3.a\tlibfuse\t-\t-\t-\t3.15.0\n' >> "$manifest"
            continue ;;
        "$prefix/lib/libsquashfuse.a"|"$prefix/lib/libsquashfuse_ll.a")
            printf '%s\tsquashfuse\t-\t-\t-\t0.5.2\n' "${input##*/}" >> "$manifest"
            continue ;;
    esac
    resolved=$(realpath -e -- "$input")
    package=$(dpkg-query -S "$resolved" | awk -F ': ' 'NR == 1 {print $1}')
    binary=$(dpkg-query -W -f='${binary:Package}\t${Version}\t${source:Package}\t${source:Version}' "$package")
    printf '%s\tubuntu\t%s\n' "$resolved" "$binary" >> "$manifest"
    install -m644 "/usr/share/doc/${package%:*}/copyright" "$licenses/AppImage-${package%:*}"
done < <(awk '$1 == "LOAD" {print $2}' runtime.link.map)
[[ $(wc -l < "$manifest") -gt 1 ]] || { echo "Empty runtime link map" >&2; exit 1; }
printf '%s\n' "$revision" > appimage-runtime-revision.txt
sha256sum runtime-x86_64 > runtime-SHA256SUMS

mkdir -- "$output"
cp runtime-x86_64 runtime.o runtime.link.map runtime-SHA256SUMS appimage-runtime-revision.txt \
    runtime-source-provenance.tsv *.tar.* "$output/"
cp -r "$licenses" "$output/"
