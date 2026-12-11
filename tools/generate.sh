#!/bin/sh
# The recompile half of build.bat on Linux: generated/ from the executables in disc/ (tools/remote_build.py
# --remote-generate runs it on the build host). Expects ps2_recomp and vu1_recomp built natively in $TOOLS
# (default ../build-linux/bin: cmake -S . -B ../build-linux -G Ninja && cmake --build ../build-linux --target
# ps2_recomp vu1_recomp). Logs go to build/recomp*.log as with build.bat.
set -e
cd "$(dirname "$0")/.."
TOOLS=${TOOLS:-../build-linux/bin}
PYTHON=${PYTHON:-python3}
mkdir -p build

# The input: the files tools/disc.py extract wrote from the player's disc (SLUS-21386 only), checked first.
"$PYTHON" tools/disc.py verify disc || exit 1

"$PYTHON" tools/prep_elf.py disc/SLUS_213.86 build/SLUS_213.86.elf
for o in BTL SKIT FIELD SFD; do
    "$PYTHON" tools/ovl2elf.py "disc/OV_PDVD_${o}_US.OVL" "build/OV_PDVD_${o}_US.elf"
done

# Function maps: the functions only reached through pointers (each module also searches the others' data).
OVLS="build/OV_PDVD_BTL_US.elf build/OV_PDVD_SKIT_US.elf build/OV_PDVD_FIELD_US.elf build/OV_PDVD_SFD_US.elf"
"$PYTHON" tools/funcmap.py build/SLUS_213.86.elf build/toa_functions.csv $OVLS
for o in btl skit field sfd; do
    O=$(echo "$o" | tr a-z A-Z)
    "$PYTHON" tools/funcmap.py "build/OV_PDVD_${O}_US.elf" "build/ovl_${o}_functions.csv" build/SLUS_213.86.elf
done

# The recompiler writes into build/recomp-out/; only the files that changed reach generated/.
rm -rf build/recomp-out
echo "Recompiling (logs: build/recomp*.log)..."
"$TOOLS/ps2_recomp" recomp/toa.toml > build/recomp.log 2>&1
for o in btl skit field sfd; do
    "$TOOLS/ps2_recomp" "recomp/ovl_$o.toml" > "build/recomp_$o.log" 2>&1
done
# ee_native.cpp's routines made from recompiled functions (generated/ee_native).
# They are made from the exact form of their functions (ram_fast = "off"), also when recomp/toa.toml has "fast":
# tools/recomp_variant.py writes that toml copy, recompiled into build/recomp-exact only for this.
"$PYTHON" -I tools/recomp_variant.py recomp/toa.toml build/toa_exact.toml build/recomp-exact
rm -rf build/recomp-exact
"$TOOLS/ps2_recomp" build/toa_exact.toml > build/recomp_exact.log 2>&1
"$PYTHON" tools/gen_local.py build/recomp-exact build/recomp-out/ee_native/ee_native_gen.inc > build/gen_local.log
rm -rf build/recomp-exact
# The VU1 microprograms as C++: every program the executables upload (tools/vu1_scan.py), with the images recorded
# with PS2X_VU1_CAPTURE=build/vu1-capture (docs/BUILDING.md) when that folder exists.
"$PYTHON" -I tools/vu1_scan.py disc build/vu1-images build/vu1-capture > build/vu1_scan.log
"$TOOLS/vu1_recomp" build/vu1-images build/recomp-out/vu1 > build/vu1_recomp.log 2>&1
# IOP sound modules compiled ahead of time (docs/findings/014, runtime/ps2xIOP/src/emulator/native/iop_aot.h).
"$PYTHON" tools/iop_recomp.py --out build/recomp-out/iop libsd modhsyn modmidi modsein cei pfm sdm > build/iop_recomp.log
"$PYTHON" tools/sync_tree.py build/recomp-out generated
