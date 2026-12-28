# Oniro emulator_watch_arm Mesa GPU driver: provenance and build

The prebuilt GPU libraries in this directory (`libgallium_dri.so`,
`libEGL.so.1.0.0`, `libGLESv2.so.2.0.0`, `libGLESv1_CM.so.1.1.0`,
`libgbm.so.1.0.0`) are **Mesa 25.0.7**, cross-compiled from source for
`arm-linux-ohosmusl` (ARMv7-A, softfp, NEON, Thumb: the 32-bit ABI of the
tree). All five come from one build, with the same drivers as the other
emulators: `llvmpipe`, `softpipe` and `virgl`.

They exist to run the 32-bit userspace of the Oppo Watch port in an
emulator. The watch itself uses its vendor's Adreno driver.

## Source

```
github.com/frankplus/third_party_mesa3d
branch oniro-watch @ bb9b5eee28b
```

This is OpenHarmony-7.0-Release @ 4b39f422c9ff plus the `arm` target in
`ohos/meson_cross_process_oniro.py`. `../x86_64/PROVENANCE.md` lists what the
branch adds to upstream, and `../arm64/PROVENANCE.md` explains why LLVM is
built from source.

## Build

```bash
# 1. an emulator_watch_arm product build, for the sysroot and the libraries
#    Mesa links against (placeholders in this directory for a first build)

# 2. LLVM 15.0.7, ARM backend only, on the host
bash device/soc/oniro/emulator/hardware/gpu/build_llvm.sh \
    --ohos-root . --product emulator_watch_arm --arch arm \
    --prefix out/emulator_watch_arm-llvm

# 3. Mesa, in the build container; deploys into this directory
sudo docker exec -u root -w /home/openharmony/workdir/out/emulator_watch_arm <container> \
    bash /home/openharmony/workdir/device/soc/oniro/emulator/hardware/gpu/arm/oniro_build_arm.sh

# 4. rebuild the product to package them
```

`EXPAT_LIB` names a static expat to link when the product build has not
produced one yet.

Deployed `libgallium_dri.so` sha256:
`5661dd80dd5c6ab4a244bf1e9bfb1bd9e11b1d3cc93236da3055fe82f58fd3cf`
(not reproducible bit for bit: build paths vary.)
