# FFmpeg native host bin2c

Imported the upstream Microsoft vcpkg port at `a51bb4d1434e6d0927ff79db8033bed8522b85df` and selected FFmpeg 8.1.2 with the exact source digest used by the product's FFmpeg overlay. The shared foundation baseline `b1b19307e2d2ec1eefbdb7ea069de7d4bcd31f01` predates `ffmpeg-bin2c`; this host-only overlay preserves the foundation baseline and the product's patched FFmpeg build. `bin2c` is built and cached for the host triplet, including Android cross builds. Source copyright and license are installed by the upstream recipe.
