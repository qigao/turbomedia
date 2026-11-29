# libvpx MinGW overlay

Based on vcpkg `libvpx` 1.16.0#2 at port tree
`6ceb7c67ef2fd1729a37204404ef21fc5647154f`. The native libvpx configure
script supports static linking for MinGW. This port selects that linkage
on MinGW, leaving the shared triplet available to the remaining packages.

Windows ARM64 selects libvpx's upstream `arm64-win64-gcc` target with the
native LLVM-MinGW compiler and no x86 NASM option. CI #4 built FFmpeg but
failed in libvpx's incorrectly selected `x86_64-win64-gcc` configuration
(`invalid output constraint '=a' in asm`). No generic CPU downgrade.
