# Use inside the container of Containerfile, which sets TT_LINUX_TRIPLET (e.g. aarch64-linux-gnu)
set(CMAKE_SYSTEM_NAME Linux)
set(TT_LINUX_TRIPLET $ENV{TT_LINUX_TRIPLET})
string(REGEX REPLACE "-.*" "" CMAKE_SYSTEM_PROCESSOR "${TT_LINUX_TRIPLET}")
set(CMAKE_LIBRARY_ARCHITECTURE ${TT_LINUX_TRIPLET})

set(CMAKE_C_COMPILER ${TT_LINUX_TRIPLET}-gcc)
set(CMAKE_CXX_COMPILER ${TT_LINUX_TRIPLET}-g++)

# The libraries of the oldest supported target, see Containerfile
set(CMAKE_SYSROOT /sysroot)
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)

# The target's libstdc++ is older than the compiler's. The static libstdc++ needs the shim of isoc23_compat.c.
# libgcc stays dynamic: glibc unwinds exiting threads with the shared libgcc_s, which must be the same unwinder as libstdc++ uses.
# The native compiler of x86_64 searches the libraries of the container before the sysroot, unless these come first.
set(TT_STATIC_RUNTIME_FLAGS "-L${CMAKE_SYSROOT}/usr/lib/${TT_LINUX_TRIPLET} -static-libstdc++ -Wl,--whole-archive /opt/compat/libisoc23_compat.a -Wl,--no-whole-archive")
set(CMAKE_EXE_LINKER_FLAGS_INIT "${TT_STATIC_RUNTIME_FLAGS}")
set(CMAKE_SHARED_LINKER_FLAGS_INIT "${TT_STATIC_RUNTIME_FLAGS}")
