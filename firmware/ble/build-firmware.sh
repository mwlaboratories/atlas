#!/usr/bin/env bash
# Build the BLE split firmware for both halves; the left half is the central
# (talks to the host) and carries the strata layer reporter on old_prototype.
# Run from the atlas devenv via `firmware`, or directly:
#
#   ./build-firmware.sh                  # old_prototype (the breakout PCB)
#   ./build-firmware.sh atlas            # the v4.x PCB
#   ADS1220=1 ./build-firmware.sh atlas  # v4.x PCB with the ADS1220 trackpoints
#   ADS1220=1 TP_LAB=1 ./build-firmware.sh atlas   # same, and the left half sends
#                                        # stick readings over USB serial for
#                                        # tools/trackpoint-tuning
#
# Out: firmware/<keyboard>_{left,right}.uf2.
#
# All modules — zmk-raw-hid and zmk-strata included — are pulled by
# config/west.yml, so our builds use the same published zmk-strata every
# zmk-config does. Uses the zmk-nix dev shell (west + SDK).
#
# Hacking on the module itself? Point the build at a local checkout instead of
# the west-cloned one by adding to the west build flags below
# (with ADS1220=1 there already is a ZMK_EXTRA_MODULES: add yours to it with a ;):
#   -DZMK_EXTRA_MODULES="$HOME/Documents/repos/zmk-strata"
# (and push to GitHub when done — west.yml is what ships).
set -euo pipefail
cd "$(dirname "$0")"

kb="${1:-old_prototype}"
case "$kb" in old_prototype|atlas) ;; *) echo "unknown keyboard: $kb" >&2; exit 1 ;; esac

ads1220="${ADS1220:-0}"
if [ "$ads1220" = 1 ]; then
  # ADS1220 strain-gauge trackpoint, one per half, for the v4.x PCB. Each half
  # gets ads1220.conf + its own ads1220_<half>.overlay (the pins differ per
  # half; the shared part is ads1220.dtsi) from config/boards/shields/atlas/.
  # Drivers: ads1220-zephyr-module + analog-axis-hires-input-zephyr-module in
  # west.yml. Register values: our bench proof, tag bench/ads1220.
  # The force curve, tap and press are our own module, atlas-tp-curve/ next to
  # this script; the build only uses it where the devicetree has an
  # atlas,tp-curve node.
  if [ "$kb" != atlas ]; then
    echo "ADS1220=1: only the atlas PCB carries an ADS1220, not '$kb'" >&2
    exit 1
  fi
fi

nix develop -c bash -euo pipefail -c '
  kb="$1"; ads1220="$2"; lab="$3"
  export ZEPHYR_BASE="$PWD/zephyr"
  [ -d .west ] || west init -l config   # fresh clone: make this a west workspace
  west update    # fetch zmk, zmk-raw-hid, zmk-strata, the trackpoint drivers
  west zephyr-export
  mkdir -p firmware
  dir="$PWD/config/boards/shields/$kb"
  for part in left right; do
    extra=()
    if [ "$ads1220" = 1 ]; then
      extra=("-DEXTRA_CONF_FILE=$dir/ads1220.conf"
             "-DEXTRA_DTC_OVERLAY_FILE=$dir/ads1220_$part.overlay"
             "-DZMK_EXTRA_MODULES=$PWD/atlas-tp-curve")
      if [ "$lab" = 1 ] && [ "$part" = left ]; then
        extra+=(-DCONFIG_ATLAS_TP_CURVE_LAB=y -DCONFIG_UART_INTERRUPT_DRIVEN=y)
      fi
    fi
    west build -p -s zmk/app -b "xiao_ble//zmk" -d "build/${kb}_$part" -- \
      -DSHIELD="${kb}_$part" -DZMK_CONFIG="$PWD/config" "${extra[@]}"
    cp "build/${kb}_$part/zephyr/zmk.uf2" "firmware/${kb}_$part.uf2"
  done
' _ "$kb" "$ads1220" "${TP_LAB:-0}"
echo "→ firmware/${kb}_{left,right}.uf2"
