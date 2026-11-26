#!/bin/sh

# Builds ffmpeg, or one of the libraries that ffmpeg depends on, from source. The libraries are built as static
# libraries and ffmpeg is built as either static or shared libraries. Only the components that gpu-screen-recorder uses
# are enabled, and with decoding enabled also the components that gpu-screen-recorder-ui uses to play and edit videos.
# This is run by meson when the "ffmpeg_static" or "ffmpeg_shared" option is enabled.
# The compilers are taken from the CC and CXX environment variables.

set -eu

usage() {
    echo "usage: $0 <library> <source-dir> <build-dir> <deps-prefix>" >&2
    echo "       $0 ffmpeg <source-dir> <build-dir> <deps-prefix> <output-dir> <install-prefix> <static|shared> <decoding: true|false>" >&2
    exit 1
}

[ $# -ge 4 ] || usage
: "${CC:?}"

library=$1
source_dir=$2
build_dir=$3
deps_prefix=$4
log_file=$build_dir/build.log
stamp_file=$deps_prefix/$library.stamp
jobs=$(nproc 2>/dev/null || echo 4)
install_destdir=
dependencies_stamp=

export PKG_CONFIG_PATH=$deps_prefix/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}

require_program() {
    if ! command -v "$1" >/dev/null 2>&1; then
        echo "error: $1 is required to build $library from source" >&2
        exit 1
    fi
}

# CMake treats the first word of $CC as the compiler. With ccache that makes cmake projects that query the compiler
# (such as x265 with -dumpversion) silently leave out code, so the launcher is passed separately.
cmake_compiler_args() {
    case $1 in
        *ccache\ *) echo "-DCMAKE_$2_COMPILER_LAUNCHER=${1%% *} -DCMAKE_$2_COMPILER=${1#* }" ;;
        *) echo "-DCMAKE_$2_COMPILER=$1" ;;
    esac
}

cmake_compilers=$(cmake_compiler_args "$CC" C)
if [ -n "${CXX:-}" ]; then
    cmake_compilers="$cmake_compilers $(cmake_compiler_args "$CXX" CXX)"
fi

require_program pkg-config
require_program make

case $library in
    nv-codec-headers)
        set -- PREFIX="$deps_prefix"
        build() {
            make -C "$source_dir" "$@" install
        }
        ;;
    x264)
        require_program nasm
        set -- --prefix="$deps_prefix" \
            --enable-static \
            --enable-pic \
            --enable-lto \
            --disable-cli \
            --disable-opencl
        build() {
            "$source_dir/configure" "$@"
            make -j"$jobs"
            make install
        }
        ;;
    opus)
        set -- --prefix="$deps_prefix" \
            --disable-shared \
            --enable-static \
            --with-pic \
            --disable-doc \
            --disable-extra-programs \
            CFLAGS="-O3 -flto -fPIC" \
            LDFLAGS="-flto"
        build() {
            "$source_dir/configure" "$@"
            make -j"$jobs"
            make install
        }
        ;;
    lame)
        set -- --prefix="$deps_prefix" \
            --disable-shared \
            --enable-static \
            --with-pic \
            --disable-decoder \
            --disable-frontend \
            --disable-analyzer-hooks \
            CFLAGS="-O3 -flto -fPIC" \
            LDFLAGS="-flto"
        build() {
            "$source_dir/configure" "$@"
            make -j"$jobs"
            make install
        }
        ;;
    mbedtls)
        require_program cmake
        require_program python3
        set -- -DCMAKE_BUILD_TYPE=Release \
            -DCMAKE_INSTALL_PREFIX="$deps_prefix" \
            -DCMAKE_INSTALL_LIBDIR=lib \
            -DCMAKE_INTERPROCEDURAL_OPTIMIZATION=ON \
            -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
            -DENABLE_TESTING=OFF \
            -DENABLE_PROGRAMS=OFF \
            -DUSE_SHARED_MBEDTLS_LIBRARY=OFF \
            -DUSE_STATIC_MBEDTLS_LIBRARY=ON
        build() {
            # The whip muxer needs dtls-srtp, which mbedtls doesn't enable by default.
            python3 "$source_dir/scripts/config.py" -f "$source_dir/include/mbedtls/mbedtls_config.h" set MBEDTLS_SSL_DTLS_SRTP
            cmake -S "$source_dir" -B "$build_dir" $cmake_compilers "$@"
            cmake --build "$build_dir" -j"$jobs"
            cmake --install "$build_dir"
        }
        ;;
    srt)
        require_program cmake
        set -- -DCMAKE_BUILD_TYPE=Release \
            -DCMAKE_INSTALL_PREFIX="$deps_prefix" \
            -DCMAKE_INSTALL_LIBDIR=lib \
            -DCMAKE_INTERPROCEDURAL_OPTIMIZATION=ON \
            -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
            -DENABLE_SHARED=OFF \
            -DENABLE_STATIC=ON \
            -DENABLE_APPS=OFF \
            -DENABLE_EXAMPLES=OFF \
            -DENABLE_TESTING=OFF \
            -DENABLE_UNITTESTS=OFF \
            -DUSE_ENCLIB=mbedtls \
            -DMBEDTLS_PREFIX="$deps_prefix" \
            -DSSL_REQUIRED_MODULES=mbedtls
        build() {
            cmake -S "$source_dir" -B "$build_dir" $cmake_compilers "$@"
            cmake --build "$build_dir" -j"$jobs"
            cmake --install "$build_dir"
        }
        ;;
    dav1d)
        require_program meson
        require_program ninja
        require_program nasm
        set -- --prefix="$deps_prefix" \
            --libdir=lib \
            --buildtype=release \
            --default-library=static \
            -Db_lto=true \
            -Db_staticpic=true \
            -Denable_tools=false \
            -Denable_examples=false \
            -Denable_tests=false \
            -Denable_docs=false
        build() {
            meson setup "$build_dir/build" "$source_dir" "$@"
            meson install -C "$build_dir/build"
        }
        ;;
    x265)
        require_program cmake
        require_program nasm
        require_program ar
        set -- -DCMAKE_BUILD_TYPE=Release \
            -DENABLE_SHARED=OFF \
            -DENABLE_CLI=OFF \
            -DENABLE_PIC=ON \
            -DENABLE_LIBNUMA=OFF
        build() {
            cmake -S "$source_dir/source" -B "$build_dir/10bit" $cmake_compilers "$@" -DHIGH_BIT_DEPTH=ON -DEXPORT_C_API=OFF
            cmake --build "$build_dir/10bit" -j"$jobs"

            cmake -S "$source_dir/source" -B "$build_dir/8bit" $cmake_compilers "$@" \
                -DCMAKE_INSTALL_PREFIX="$deps_prefix" \
                -DLIB_INSTALL_DIR=lib \
                -DEXTRA_LIB="$build_dir/10bit/libx265.a" \
                -DLINKED_10BIT=ON
            cmake --build "$build_dir/8bit" -j"$jobs"
            cmake --install "$build_dir/8bit"

            # The 8-bit library calls into the 10-bit library for 10-bit encoding, so they are combined into one library.
            printf 'CREATE libx265.a\nADDLIB 8bit/libx265.a\nADDLIB 10bit/libx265.a\nSAVE\nEND\n' | ar -M
            cp libx265.a "$deps_prefix/lib/libx265.a"
        }
        ;;
    svt-av1)
        require_program cmake
        require_program nasm
        # With lto, gcc optimizes svt-av1 together with ffmpeg and then assumes a 32-byte aligned stack in avx2 functions
        # that run on threads with a 16-byte aligned stack, which crashes on the first encoded frame.
        set -- -DCMAKE_BUILD_TYPE=Release \
            -DCMAKE_INSTALL_PREFIX="$deps_prefix" \
            -DCMAKE_INSTALL_LIBDIR=lib \
            -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
            -DBUILD_SHARED_LIBS=OFF \
            -DBUILD_APPS=OFF \
            -DBUILD_TESTING=OFF \
            -DSVT_AV1_LTO=OFF
        build() {
            cmake -S "$source_dir" -B "$build_dir" $cmake_compilers "$@"
            cmake --build "$build_dir" -j"$jobs"
            cmake --install "$build_dir"
        }
        ;;
    libvpx)
        require_program nasm
        set -- --prefix="$deps_prefix" \
            --as=nasm \
            --enable-pic \
            --enable-static \
            --disable-shared \
            --disable-examples \
            --disable-tools \
            --disable-docs \
            --disable-unit-tests \
            --disable-vp8-decoder \
            --disable-vp9-decoder
        build() {
            "$source_dir/configure" "$@"
            make -j"$jobs"
            make install
        }
        ;;
    ffmpeg)
        [ $# -eq 8 ] || usage
        output_dir=$5
        install_prefix=$6
        linking=$7
        decoding=$8
        dependencies_stamp=$(for dependency_stamp in "$deps_prefix"/*.stamp; do [ "$dependency_stamp" = "$stamp_file" ] || cat "$dependency_stamp"; done | cksum)

        require_program nasm

        encoders=aac,flac,libx264,libopus,libmp3lame,h264_nvenc,hevc_nvenc,av1_nvenc,h264_vaapi,hevc_vaapi,vp8_vaapi,vp9_vaapi,h264_vulkan,hevc_vulkan
        muxers=mp4,mov,matroska,webm,flv,mpegts,hls,whip,mp3
        protocols=file,pipe,tcp,udp,http,https,tls,rtmp,rtmps,libsrt
        filters=abuffer,abuffersink,amix,aresample,aformat,anull

        if pkg-config --atleast-version=1.16 libva; then
            encoders=$encoders,av1_vaapi
        else
            echo "warning: libva is too old for av1 vaapi encoding" >&2
        fi

        if pkg-config --atleast-version=1.4.317 vulkan; then
            encoders=$encoders,av1_vulkan
        else
            echo "warning: the vulkan headers are too old for av1 vulkan encoding" >&2
        fi

        if [ "$decoding" = true ]; then
            encoders=$encoders,libx265,libsvtav1,libvpx_vp8,libvpx_vp9,mjpeg
            filters=$filters,buffer,buffersink,hwupload,scale_vaapi,volume
        fi

        # ffmpeg ignores $CC and the same compiler as gpu-screen-recorder has to be
        # used because lto objects are not compatible between compilers.
        # ffmpeg is not built with lto because gcc then skips the stack realignment for 32-byte aligned local arrays
        # (LOCAL_ALIGNED_32), which randomly crashes the avx2 vp9 decoder depending on the stack alignment at startup.
        set -- --cc="$CC" \
            --pkg-config-flags=--static \
            --disable-debug \
            --disable-everything \
            --disable-autodetect \
            --disable-programs \
            --disable-doc \
            --disable-avdevice \
            --enable-pic \
            --enable-gpl \
            --enable-version3 \
            --enable-network \
            --enable-encoder="$encoders" \
            --enable-muxer="$muxers" \
            --enable-protocol="$protocols" \
            --enable-filter="$filters" \
            --enable-bsf=extract_extradata \
            --enable-libx264 \
            --enable-libopus \
            --enable-libmp3lame \
            --enable-libsrt \
            --enable-mbedtls \
            --enable-ffnvcodec \
            --enable-nvenc \
            --enable-cuda \
            --enable-vaapi \
            --enable-vulkan

        case $linking in
            static)
                set -- "$@" --prefix="$output_dir" --enable-static --disable-shared
                ;;
            shared)
                set -- "$@" --prefix="$install_prefix" --enable-shared --disable-static --enable-rpath
                install_destdir=$output_dir
                ;;
            *)
                usage
                ;;
        esac

        if [ "$decoding" = true ]; then
            set -- "$@" \
                --enable-decoder=h264,hevc,av1,vp8,vp9,libdav1d,h264_cuvid,hevc_cuvid,av1_cuvid,vp8_cuvid,vp9_cuvid,aac,opus,flac,mp3float \
                --enable-hwaccel=h264_vaapi,hevc_vaapi,av1_vaapi,vp8_vaapi,vp9_vaapi,h264_nvdec,hevc_nvdec,av1_nvdec,vp8_nvdec,vp9_nvdec \
                --enable-demuxer=mov,matroska,flv,mpegts,mp3 \
                --enable-parser=h264,hevc,av1,vp8,vp9,aac,opus,flac,mpegaudio \
                --enable-libdav1d \
                --enable-libx265 \
                --enable-libsvtav1 \
                --enable-libvpx \
                --enable-cuvid \
                --enable-nvdec
        else
            set -- "$@" --disable-swscale
        fi

        build() {
            "$source_dir/configure" "$@"
            make -j"$jobs"
            rm -rf "$output_dir"
            make install DESTDIR="$install_destdir"
        }
        ;;
    *)
        echo "error: unknown library $library" >&2
        exit 1
        ;;
esac

# Rebuilding takes a long time, only do it when the source or the configuration changed.
stamp="$source_dir $CC ${CXX:-} $install_destdir $dependencies_stamp $*"
if [ -f "$stamp_file" ] && [ "$(cat "$stamp_file")" = "$stamp" ]; then
    exit 0
fi

rm -rf "$build_dir"
mkdir -p "$build_dir"

echo "Building $library, this takes a while. Output is written to $log_file" >&2

# set -e is ignored in a subshell whose status is checked with || or if, so the status is checked separately.
set +e
(
    set -e
    cd "$build_dir"
    build "$@"
) >"$log_file" 2>&1
build_status=$?
set -e

if [ $build_status -ne 0 ]; then
    echo "error: failed to build $library, see $log_file for details:" >&2
    tail -n 30 "$log_file" >&2
    exit 1
fi

printf '%s' "$stamp" > "$stamp_file"
