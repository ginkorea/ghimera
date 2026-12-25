# Cross toolchain for an arm64 board (aarch64, Debian 13 trixie) from an x86_64 build box: clang with a
# Debian arm64 sysroot (the .debs of the libraries the target itself carries) and binutils' aarch64 ld.
# GHN_SYSROOT and GHN_CROSS_BINUTILS are set by native/tools/build-aarch64.sh.
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)
set(CMAKE_SYSROOT $ENV{GHN_SYSROOT})
set(CMAKE_C_COMPILER clang)
set(CMAKE_CXX_COMPILER clang++)
set(CMAKE_C_COMPILER_TARGET aarch64-linux-gnu)
set(CMAKE_CXX_COMPILER_TARGET aarch64-linux-gnu)
set(CMAKE_EXE_LINKER_FLAGS_INIT "-fuse-ld=$ENV{GHN_CROSS_BINUTILS}/aarch64-linux-gnu-ld -Wl,-rpath-link,$ENV{GHN_SYSROOT}/usr/lib/aarch64-linux-gnu -Wl,-rpath-link,$ENV{GHN_SYSROOT}/lib/aarch64-linux-gnu")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(ENV{PKG_CONFIG_SYSROOT_DIR} $ENV{GHN_SYSROOT})
set(ENV{PKG_CONFIG_LIBDIR} "$ENV{GHN_SYSROOT}/usr/lib/aarch64-linux-gnu/pkgconfig:$ENV{GHN_SYSROOT}/usr/share/pkgconfig")
