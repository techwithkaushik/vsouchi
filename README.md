# vSouchi

vSouchi provides rootless virtual Linux device nodes backed by Android hardware services.

## Downloads

Download the bundle matching the Linux userspace architecture from the [latest release](https://github.com/techwithkaushik/vsouchi/releases/latest):

| Linux userspace | Bundle |
| --- | --- |
| 32-bit ARM (ARMv7 hard-float) | `vsouchi-arm32.tar.gz` |
| 64-bit ARM (AArch64) | `vsouchi-aarch64.tar.gz` |
| 64-bit x86 | `vsouchi-x86_64.tar.gz` |

For Termux, check the userspace architecture with `dpkg --print-architecture` or `uname -m`. Use the ARM32 bundle only with an ARM hard-float (armhf) userspace; use the AArch64 bundle with an arm64 userspace.

## Termux setup

Download the matching archive, for example on ARM32:

```sh
curl -fLO https://github.com/techwithkaushik/vsouchi/releases/latest/download/vsouchi-arm32.tar.gz
mkdir -p "$HOME/.vsouchi"
tar -xf vsouchi-arm32.tar.gz -C "$HOME/.vsouchi"
"$HOME/.vsouchi/vsouchi.sh" >/dev/null 2>&1 &
```

For AArch64, replace the archive name with `vsouchi-aarch64.tar.gz`.

The vSouchi app requests required Android permissions on first launch. If no prompt appears, grant them from Android App Info.

Test with `v4l-utils` installed:

```sh
LD_PRELOAD="$HOME/.vsouchi/libvsouchi.so" v4l2-ctl --all
```

To stop the service:

```sh
pkill -f vsouchi
```

## PRoot setup

Start vSouchi in Termux first, then copy the glibc shim into Termux's shared temporary directory:

```sh
cp "$HOME/.vsouchi/libvsouchi-glibc.so" "$TMPDIR/"
```

Launch the PRoot distro with shared tmp, then test:

```sh
VDEV_PATH=/tmp/vdev LD_PRELOAD=/tmp/libvsouchi-glibc.so v4l2-ctl -D
```

## Build

Clone with the libyuv submodule:

```sh
git clone --recurse-submodules https://github.com/techwithkaushik/vsouchi.git
```

Build Android APKs with Gradle:

```sh
./gradlew :app:assembleDebug
```

Build a Bionic shim for one Android ABI (repeat with a separate build directory for each ABI):

```sh
cmake -S app/src/main/cpp -B build-bionic-arm32 \
  -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=armeabi-v7a -DANDROID_PLATFORM=android-26 -DBUILD_SHIM=libc
cmake --build build-bionic-arm32
```

Build the ARM32 glibc shim on an x86_64 Linux host with the ARM hard-float cross compiler:

```sh
cmake -S app/src/main/cpp -B build-glibc-arm32 \
  -DBUILD_SHIM=glibc -DCMAKE_C_COMPILER=arm-linux-gnueabihf-gcc
cmake --build build-glibc-arm32
```

The Android NDK ABI name is `armeabi-v7a`; the corresponding Linux hard-float cross toolchain is `arm-linux-gnueabihf`. See the [Android ABI documentation](https://developer.android.com/ndk/guides/abis).
