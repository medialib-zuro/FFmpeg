#!/bin/bash
set -e

SOURCE_DIR="/d/git/ffmpeg"
OUTPUT_DIR="$SOURCE_DIR/build"
JOBS=$(nproc 2>/dev/null || echo 4)
STATIC_BUILD="${STATIC_BUILD:-1}"
BUILD_MODE="${1:-relink}"

if [ "$BUILD_MODE" = "-h" ] || [ "$BUILD_MODE" = "--help" ]; then
    echo ""
    echo "Usage: bash build_ffmpeg.sh [MODE]"
    echo ""
    echo "Modes:"
    echo "  full     Full build: install deps + configure + make + install + collect"
    echo "  relink   Relink only (default): delete exe + make (skip configure, for libbrt updates)"
    echo ""
    echo "Environment variables:"
    echo "  STATIC_BUILD=1   Static build (standalone .exe, no DLLs needed)"
    echo "  STATIC_BUILD=0   Shared build (.exe + DLLs, default)"
    echo ""
    echo "Examples:"
    echo "  bash build_ffmpeg.sh              Shared build (full)"
    echo "  STATIC_BUILD=1 bash build_ffmpeg.sh        Static build (full)"
    echo "  STATIC_BUILD=1 bash build_ffmpeg.sh relink Static relink (after libbrt update)"
    echo ""
    exit 0
fi

echo ""
echo "========================================"
echo "  FFmpeg Windows Build Script"
echo "  Target: ffmpeg.exe + ffplay.exe + ffprobe.exe"
echo "========================================"
echo ""

echo "[INFO] Source: $SOURCE_DIR"
echo "[INFO] Output: $OUTPUT_DIR"
echo "[INFO] Jobs:   $JOBS"
echo "[INFO] Static: $STATIC_BUILD"
echo "[INFO] Mode:   $BUILD_MODE"
echo ""

if [ "$BUILD_MODE" = "relink" ]; then
    echo "========================================"
    echo "  Relink Mode"
    echo "  Delete exe + make (skip configure)"
    echo "========================================"
    echo ""

    cd "$SOURCE_DIR"

    if [ ! -f "ffbuild/config.mak" ]; then
        echo "[ERROR] Not configured yet. Run full build first."
        exit 1
    fi

    echo "[INFO] Removing executables to force relink..."
    for exe in ffmpeg.exe ffplay.exe ffprobe.exe; do
        if [ -f "$SOURCE_DIR/$exe" ]; then
            rm -f "$SOURCE_DIR/$exe"
            echo "  Removed: $exe"
        fi
    done
    echo ""

    echo "[INFO] Running make ($JOBS parallel jobs)..."
    make -j"$JOBS"
else
    # Step 1: Install dependencies
    echo "========================================"
    echo "  Step 1: Install build dependencies"
    echo "========================================"

    echo "[INFO] Installing MSYS packages..."
    pacman -S --noconfirm --needed make diffutils 2>&1 | grep -v "is up to date" || true

    echo "[INFO] Installing MinGW-w64 toolchain and SDL2..."
    pacman -S --noconfirm --needed \
        mingw-w64-x86_64-gcc \
        mingw-w64-x86_64-make \
        mingw-w64-x86_64-pkgconf \
        mingw-w64-x86_64-SDL2 \
        mingw-w64-x86_64-nasm \
        mingw-w64-x86_64-yasm \
        mingw-w64-x86_64-zlib \
        2>&1 | grep -v "is up to date" || true

    echo "[INFO] Verifying build tools..."
    echo "  GCC:   $(gcc --version 2>&1 | head -1)"
    echo "  Make:  $(make --version 2>&1 | head -1)"
    echo "  NASM:  $(nasm --version 2>&1)"
    echo "  SDL2:  $(pkg-config --modversion sdl2 2>&1)"
    echo ""

    echo "[INFO] Checking libbrt..."
    if pkg-config --exists libbrt 2>/dev/null; then
        echo "  libbrt: $(pkg-config --modversion libbrt 2>&1) [OK]"
        ENABLE_LIBBRT="--enable-libbrt"
    else
        echo "  libbrt: not found [SKIP]"
        ENABLE_LIBBRT=""
    fi
    echo ""

    # Step 2: Configure
    echo "========================================"
    echo "  Step 2: Configure FFmpeg"
    echo "========================================"

    cd "$SOURCE_DIR"

    if [ "$STATIC_BUILD" = "1" ]; then
        echo "[INFO] Static build mode - producing standalone .exe files"
        ./configure \
            --prefix="$OUTPUT_DIR" \
            --enable-gpl \
            --enable-version3 \
            --enable-nonfree \
            --enable-ffplay \
            --enable-ffmpeg \
            --enable-ffprobe \
            --enable-sdl2 \
            $ENABLE_LIBBRT \
            --arch=x86_64 \
            --target-os=mingw64 \
            --enable-w32threads \
            --disable-doc \
            --disable-shared \
            --enable-static \
            --enable-debug \
            --disable-optimizations \
            --disable-stripping \
            --extra-cflags='-fPIC -g -O0' \
            --pkg-config-flags="--static" \
            --extra-ldflags='-static' \
            --extra-libs='-lmingw32 -lsetupapi -lole32 -loleaut32 -luuid -ladvapi32 -lshell32 -lwinmm -limm32 -ldinput8 -ldxguid -lversion -lcfgmgr32 -lpsapi -luser32 -lgdi32 -lcomdlg32 -lws2_32 -lsecur32 -lbcrypt -lshlwapi -lstrmiids -lkernel32 -lntdll'
    else
        echo "[INFO] Shared build mode - .exe files require DLLs"
        ./configure \
            --prefix="$OUTPUT_DIR" \
            --enable-gpl \
            --enable-version3 \
            --enable-nonfree \
            --enable-ffplay \
            --enable-ffmpeg \
            --enable-ffprobe \
            --enable-sdl2 \
            $ENABLE_LIBBRT \
            --arch=x86_64 \
            --target-os=mingw64 \
            --enable-w32threads \
            --disable-doc \
            --disable-static \
            --enable-shared \
            --enable-debug \
            --disable-optimizations \
            --disable-stripping \
            --extra-cflags='-fPIC -g -O0'
    fi

    echo "[INFO] Configure complete!"

    if grep -q "^CONFIG_FFPLAY=1\|^CONFIG_FFPLAY=yes" ffbuild/config.mak 2>/dev/null; then
        echo "[INFO] CONFIG_FFPLAY enabled - ffplay will be built!"
    else
        echo "[WARN] CONFIG_FFPLAY not enabled! SDL2 may not be detected."
    fi

    if grep -q "^CONFIG_SDL2=1\|^CONFIG_SDL2=yes" ffbuild/config.mak 2>/dev/null; then
        echo "[INFO] CONFIG_SDL2 enabled - SDL2 detected!"
    else
        echo "[WARN] CONFIG_SDL2 not enabled!"
    fi
fi

# Step 3: Build
echo "========================================"
echo "  Step 3: Build FFmpeg ($JOBS parallel jobs)"
echo "========================================"

make -j"$JOBS"

echo "[INFO] Build complete!"
echo ""

# Step 4: Install
echo "========================================"
echo "  Step 4: Install FFmpeg"
echo "========================================"

mkdir -p "$OUTPUT_DIR"
make install

echo "[INFO] Install complete!"
echo ""

echo "[INFO] Copying executables to C:\Windows\System32..."
SYSTEM32_DIR="/c/Windows/System32"
for exe in ffmpeg.exe ffplay.exe ffprobe.exe; do
    if [ -f "$SOURCE_DIR/$exe" ]; then
        cp "$SOURCE_DIR/$exe" "$SYSTEM32_DIR/$exe"
        echo "  Copied: $exe -> $SYSTEM32_DIR/$exe"
    else
        echo "[WARN] Not found: $exe, skip copying to System32"
    fi
done
echo ""

# Step 5: Collect outputs
echo "========================================"
echo "  Step 5: Collect build artifacts"
echo "========================================"


FOUND=0
for exe in ffmpeg.exe ffplay.exe ffprobe.exe; do
    if [ -f "$SOURCE_DIR/$exe" ]; then
        FOUND=$((FOUND + 1))
    else
        echo "No $exe found. Check build logs."
    fi
done

if [ "$STATIC_BUILD" != "1" ]; then
    echo ""
    echo "[INFO] Copying required DLLs for shared build..."
    DLLS="SDL2.dll zlib1.dll libiconv-2.dll liblzma-5.dll libgcc_s_seh-1.dll libstdc++.dll libwinpthread-1.dll"
    if [ -f "/mingw64/bin/libbrt.dll" ]; then
        DLLS="$DLLS libbrt.dll"
    fi
    for dll in $DLLS; do
        if [ -f "/mingw64/bin/$dll" ]; then
            cp "/mingw64/bin/$dll" "$OUTPUT_DIR/$dll"
            echo "[INFO] Copied: $dll"
        fi
    done
fi

echo ""
echo "========================================"
echo "  Build Summary"
echo "========================================"
echo "  Output directory: $OUTPUT_DIR"
echo "  Executables found: $FOUND"
if [ "$STATIC_BUILD" = "1" ]; then
    echo "  Build type: static (standalone .exe)"
    echo ""
    echo "[INFO] Verifying static linkage..."
    SYSTEM_DLLS="KERNEL32.dll|ntdll.dll|msvcrt.dll|ADVAPI32.dll|GDI32.dll|USER32.dll|COMDLG32.dll|SHELL32.dll|OLE32.dll|OLEAUT32.dll|UUID.dll|SETUPAPI.dll|WINMM.dll|IMM32.dll|WS2_32.dll|Secur32.dll|bcrypt.dll|SHLWAPI.dll|VERSION.dll|PSAPI.DLL|cfgmgr32.dll|dxguid.dll|dinput8.dll|AVICAP32.dll"
    for exe in ffmpeg.exe ffplay.exe ffprobe.exe; do
        if [ -f "$OUTPUT_DIR/$exe" ]; then
            ALL_DLLS=$(objdump -p "$OUTPUT_DIR/$exe" 2>/dev/null | grep "DLL Name" | sed 's/.*DLL Name: *//')
            THIRD_PARTY=$(echo "$ALL_DLLS" | grep -ivE "^($SYSTEM_DLLS)$" || true)
            DLL_COUNT=$(echo "$ALL_DLLS" | wc -l | tr -d ' ')
            SIZE=$(du -m "$OUTPUT_DIR/$exe" 2>/dev/null | cut -f1)
            if [ -z "$THIRD_PARTY" ]; then
                THIRD_COUNT=0
            else
                THIRD_COUNT=$(echo "$THIRD_PARTY" | wc -l | tr -d ' ')
            fi
            if [ "$THIRD_COUNT" -eq 0 ]; then
                echo "  $exe (${SIZE} MB): STATIC OK ($DLL_COUNT system DLLs, 0 third-party DLLs)"
            else
                echo "  $exe (${SIZE} MB): NOT FULLY STATIC ($DLL_COUNT system + $THIRD_COUNT third-party DLLs)"
                echo "    Third-party: $THIRD_PARTY"
            fi
        fi
    done
else
    echo "  Build type: shared (.exe + DLLs)"
fi

echo ""
echo "Usage:"
echo "  ffmpeg:  $OUTPUT_DIR/ffmpeg.exe -i input.mp4 -c:v libx264 output.mp4"
echo "  ffplay:  $OUTPUT_DIR/ffplay.exe video.mp4"
echo "  ffprobe: $OUTPUT_DIR/ffprobe.exe -show_format video.mp4"