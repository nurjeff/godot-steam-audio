#!/usr/bin/env bash
# Builds phonon.dll, libphonon.so or libphonon.dylib with a newer Embree, ISPC and Intel IPP than Valve ships.
# Windows: Git Bash with WinLibs (Clang) on PATH. Linux: GCC and CMake; the CI builds the one to ship, on an old glibc.
# macOS: Xcode and CMake, for Apple Silicon only (Intel Macs are not covered); Valve's own library has no Embree there.
# Usage: phonon/build.sh [work folder]; the result is in <work folder>/out.
set -euo pipefail

STEAM_AUDIO=b93101c9dc1c80c7489b15755aea3e2b69873077
EMBREE=3b7e4ee746ce8ed25b206fb2f4d2709e9f8109ce # v4.5.0
ISPC=1.32.0
ISPC_MACOS_SHA256=efc5180095554628c01022507329ba7a2141c7ba97cf1bccc2df85dc47874e02
IPP=2026.2.0
IPP_NUGET=$IPP.420
# The versions steam-audio/core/build/dependencies.json asks for.
FLATBUFFERS=6df40a2471737b27271bdd9b900ab5f3aec746c7
ZLIB=51b7f2abdade71cd9bb0e7a373ef2610ec6f9daf
MYSOFA=dd315a8ec1fee7193d40e4a59b12c5590a4a918c
CATCH=3b18d9e962835100d7e12ac80d22882e408e40dc

here=$(cd "$(dirname "$0")" && pwd)
mkdir -p "${1:-$here/work}" && cd "${1:-$here/work}"
cpus=$(nproc 2> /dev/null || sysctl -n hw.ncpu)
jobs=${JOBS:-$((cpus > 8 ? cpus - 4 : cpus))}
isa=AVX512
flatc=(-DCMAKE_C_COMPILER=gcc -DCMAKE_CXX_COMPILER=g++ -DCMAKE_EXE_LINKER_FLAGS=-static)
if [ "$(uname -s)" = Linux ]; then
    os=linux platform=linux-x64 ispc=linux.tar.gz library=libphonon.so
    root=$(pwd)
    compilers=(-DCMAKE_C_COMPILER=gcc -DCMAKE_CXX_COMPILER=g++ -DCMAKE_POSITION_INDEPENDENT_CODE=ON -DCMAKE_C_FLAGS=-fPIC) # libmysofa turns the option off
    phonon=(-DCMAKE_{SHARED,EXE}_LINKER_FLAGS="-static-libstdc++ -static-libgcc")
elif [ "$(uname -s)" = Darwin ]; then
    [ "$(uname -m)" = arm64 ] || { echo "Only Apple Silicon is covered."; exit 1; }
    os=macos platform=osx ispc=macOS.arm64.tar.gz library=libphonon.dylib
    root=$(pwd)
    isa=NEON
    export MACOSX_DEPLOYMENT_TARGET=11.0
    compilers=(-DCMAKE_OSX_ARCHITECTURES=arm64 -DCMAKE_OSX_DEPLOYMENT_TARGET=$MACOSX_DEPLOYMENT_TARGET -DCMAKE_POSITION_INDEPENDENT_CODE=ON)
    flatc=("${compilers[@]}")
    phonon=(-DSTEAMAUDIO_ENABLE_IPP=OFF) # x86 only; Apple's Accelerate does the FFT, as in Valve's library
else
    os=windows platform=windows-x64 ispc=windows.zip library=phonon.dll
    root=$(pwd -W)
    # Clang, not GCC: GCC spills AVX registers to unaligned stack slots on Win64.
    compilers=(-DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++)
    phonon=("-DCMAKE_CXX_STANDARD_LIBRARIES=-lpthread -lkernel32 -luser32 -ladvapi32 -lole32" -DCMAKE_{SHARED,EXE}_LINKER_FLAGS="-static -fuse-ld=lld")
fi
command -v ninja > /dev/null && export CMAKE_GENERATOR=Ninja

fetch() { # folder url revision
    [ -f "$1/.git/fetched" ] && return
    git init -q "$1" && git -C "$1" fetch -q --depth 1 "$2" "$3" && git -C "$1" checkout -q FETCH_HEAD && touch "$1/.git/fetched"
}
unpack() { # folder url [sha256]
    [ -d "$1" ] && return
    curl -fsSL -o "$1.pack" "$2"
    [ -z "${3:-}" ] || echo "$3  $1.pack" | shasum -a 256 -c - > /dev/null || return 1
    mkdir "$1"
    case $2 in
        *.tar.gz) tar -xzf "$1.pack" -C "$1" ;;
        *) unzip -q "$1.pack" -d "$1" ;;
    esac
}
unpack_ipp() {
    if [ $os = windows ]; then
        unpack ipp-static "https://api.nuget.org/v3-flatcontainer/intelipp.static.win-x64/$IPP_NUGET/intelipp.static.win-x64.$IPP_NUGET.nupkg"
        unpack ipp-include "https://api.nuget.org/v3-flatcontainer/intelipp.devel.win-x64/$IPP_NUGET/intelipp.devel.win-x64.$IPP_NUGET.nupkg"
    elif [ $os = linux ]; then
        local pypi=https://files.pythonhosted.org/packages/py2.py3/i wheel=$IPP-py2.py3-none-manylinux_2_28_x86_64.whl
        unpack ipp-static "$pypi/ipp-static/ipp_static-$wheel"
        unpack ipp-include "$pypi/ipp-include/ipp_include-$wheel"
    fi
}
parallel() { # commands; fails if one of them does
    local pids=() pid
    for command in "$@"; do eval "$command" & pids+=($!); done
    for pid in "${pids[@]}"; do wait "$pid"; done
}
configure() { # name source options...
    local name=$1 source=$2; shift 2
    cmake -DCMAKE_BUILD_TYPE=Release "${compilers[@]}" \
        -DCMAKE_POLICY_VERSION_MINIMUM=3.5 -DCMAKE_INSTALL_PREFIX="$root/install/$name" -S "$source" -B "build/$name" "$@"
}

parallel \
    "fetch steam-audio https://github.com/ValveSoftware/steam-audio.git $STEAM_AUDIO" \
    "fetch embree https://github.com/RenderKit/embree.git $EMBREE" \
    "fetch flatbuffers https://github.com/google/flatbuffers.git $FLATBUFFERS" \
    "fetch zlib https://github.com/madler/zlib.git $ZLIB" \
    "fetch mysofa https://github.com/hoene/libmysofa.git $MYSOFA" \
    "fetch catch https://github.com/catchorg/Catch2.git $CATCH" \
    "unpack ispc https://github.com/ispc/ispc/releases/download/v$ISPC/ispc-v$ISPC-$ispc $([ $os = macos ] && echo $ISPC_MACOS_SHA256)" \
    unpack_ipp
if git -C steam-audio diff --quiet -- core; then
    git -C steam-audio apply --ignore-whitespace "$here/steam-audio.patch"
    # Embree runs on ARM too, but every use of it is compiled for x86 only.
    grep -rl IPL_USES_EMBREE steam-audio/core/src --include='*.h' --include='*.cpp' |
        xargs perl -pi -e 's/(IPL_USES_EMBREE\) && \(defined\(IPL_CPU_X86\) \|\| defined\(IPL_CPU_X64\))\)/$1 || defined(IPL_CPU_ARM64))/'
fi

build_embree() {
    configure embree embree -DCOMPILER_HAS_SYCL_SUPPORT=OFF -DEMBREE_STATIC_LIB=ON -DEMBREE_ISPC_SUPPORT=OFF -DBUILD_TESTING=OFF \
        -DEMBREE_TUTORIALS=OFF -DEMBREE_TASKING_SYSTEM=INTERNAL -DEMBREE_LIBRARY_NAME=embree -DEMBREE_MAX_ISA=$isa \
        -DEMBREE_GEOMETRY_{QUADS,LINES,HAIR,SUBDIV,USER,GRID,POINT}=OFF
    cmake --build build/embree -j "$jobs"
    cmake --install build/embree
}
build_mysofa() {
    configure zlib zlib
    cmake --build build/zlib --target zlibstatic
    cp build/zlib/lib*.a build/zlib/libzlibstatic.a 2> /dev/null || true
    configure mysofa mysofa -DBUILD_SHARED_LIBS=OFF -DBUILD_TESTS=OFF \
        -DZLIB_LIBRARY="$root/build/zlib/libzlibstatic.a" "-DZLIB_INCLUDE_DIR=$root/zlib;$root/build/zlib"
    cmake --build build/mysofa
}
build_flatbuffers() {
    # This old FlatBuffers compiler crashes when a current compiler optimises it.
    perl -pi -e 's/-Werror[^ "]*//g; s/-pedantic/-w/g' flatbuffers/CMakeLists.txt
    configure flatbuffers flatbuffers -DCMAKE_BUILD_TYPE=Debug "${flatc[@]}" \
        "-DCMAKE_CXX_FLAGS=-include cstdint" \
        -DFLATBUFFERS_BUILD_{FLATLIB,FLATHASH,TESTS}=OFF
    cmake --build build/flatbuffers -j "$jobs"
}
parallel build_embree build_mysofa build_flatbuffers

deps=steam-audio/core/deps
lib=lib/$platform
mkdir -p $deps/{embree,mysofa,zlib}/{include,$lib/release} $deps/ipp/{include,$lib} $deps/{flatbuffers,catch}/include $deps/{flatbuffers,ispc}/bin/$platform
cp -r install/embree/include/embree4/. $deps/embree/include
cp install/embree/lib/*.a $deps/embree/$lib/release
cp mysofa/src/hrtf/mysofa.h $(find build/mysofa -name mysofa_export.h) $deps/mysofa/include
cp build/mysofa/src/libmysofa.a $deps/mysofa/$lib/release
cp zlib/*.h build/zlib/*.h $deps/zlib/include
cp build/zlib/libz*.a $deps/zlib/$lib/release
if [ $os != macos ]; then
    cp -r "$(dirname "$(find ipp-include -path '*/ipp/ipp.h')")"/. $deps/ipp/include
    find ipp-static \( -name 'ipp*mt.lib' -o -name 'libipp*.a' \) | grep -E '/(lib)?ipp(core|vm|s)(mt)?\.' | xargs -I{} cp {} $deps/ipp/$lib
fi
cp -r flatbuffers/include/flatbuffers $deps/flatbuffers/include
cp build/flatbuffers/flatc* $deps/flatbuffers/bin/$platform
cp ispc/*/bin/ispc* $deps/ispc/bin/$platform
cp catch/single_include/catch.hpp $deps/catch/include
# Assigns through a reference member, which current compilers reject even though nothing calls it.
perl -0pi -e 's/(TableKeyComparator &operator=\(const TableKeyComparator &other\)) \{.*?\n    \}/$1 = delete;/s' $deps/flatbuffers/include/flatbuffers/flatbuffers.h

configure phonon steam-audio/core "-DCMAKE_CXX_FLAGS_RELEASE=-O3 -DNDEBUG" "${phonon[@]}" \
    -DSTEAMAUDIO_BUILD_{ITESTS,DOCS,SAMPLES,BENCHMARKS}=OFF -DSTEAMAUDIO_ENABLE_{RADEONRAYS,TRUEAUDIONEXT}=OFF
# Without this, a missing Embree is only a line in the log and a much slower library.
if grep NOTFOUND build/phonon/CMakeCache.txt | grep -vE "_DEBUG|^CMAKE_"; then exit 1; fi
cmake --build build/phonon -j "$jobs"
(cd steam-audio/core/src/test && "$root/build/phonon/src/test/phonon_test" | grep -E "^(All tests|test cases|assertions)")

mkdir -p out
if [ $os = windows ]; then
    strip --strip-all -o out/phonon.dll build/phonon/src/core/libphonon.dll
    { echo "LIBRARY phonon.dll"; echo EXPORTS; objdump -p out/phonon.dll | grep -oE '\bipl[A-Z]\w+' | sort -u; } > out/phonon.def
    dlltool -d out/phonon.def -D phonon.dll -l out/phonon.lib -m i386:x86-64
elif [ $os = macos ]; then
    strip -x -o out/libphonon.dylib build/phonon/src/core/libphonon.dylib
else
    strip --strip-all -o out/libphonon.so build/phonon/src/core/libphonon.so
fi
cp steam-audio/core/src/core/{phonon.h,phonon_interfaces.h} build/phonon/src/core/phonon_version.h out
# The tests above link the code statically; this loads the library as the game does.
g++ -O2 -std=c++17 -Iout "$here/benchmark.cpp" -o out/benchmark $([ $os = windows ] && echo -static || echo -ldl)
out/benchmark out/$library "$jobs"
ls -l out
