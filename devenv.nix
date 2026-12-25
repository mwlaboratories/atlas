{ pkgs, ... }:

let
  # keymap-drawer (caksoylar) — parses config/old_prototype.keymap and renders the
  # layer diagram in images/keymap.svg. Built from ./nix/ because the version
  # we pin (0.22.1) needs tree-sitter 0.24.0 + a devicetree grammar.
  keymap-drawer = pkgs.python3Packages.callPackage ./nix/keymap-drawer.nix { };
in
{
  packages = with pkgs; [
    just
    python3
    wl-clipboard
    keymap-drawer
  ];

  # Regenerate images/keymap.svg (the layer diagram in readme.org) from the
  # active keymap via keymap-drawer. Named draw-keymap to avoid shadowing
  # keymap-drawer's own `keymap` console script (which this calls).
  scripts.draw-keymap.exec = ''
    cd "''${DEVENV_ROOT}"
    keymap -c nix/keymap-drawer.yaml parse \
      -z firmware/ble/config/old_prototype.keymap -c 10 -o nix/keymap.yaml
    keymap -c nix/keymap-drawer.yaml draw nix/keymap.yaml \
      -n "33333+2 2+33333" -o images/keymap.svg
    echo "→ images/keymap.svg"
  '';

  # Build both BLE firmware halves; old_prototype (the default) has the strata
  # layer reporter (zmk-strata, pulled via west.yml) baked into the central.
  # Arguments go to build-firmware.sh (`firmware atlas`). Logic lives there to avoid Nix
  # string-escaping; it drops into the zmk-nix dev shell for west + the SDK.
  scripts.firmware.exec = ''
    exec bash "''${DEVENV_ROOT}/firmware/ble/build-firmware.sh" "$@"
  '';

  enterShell = ''
    echo ""
    echo "  atlas — keymap drawing + ZMK firmware"
    echo "  draw-keymap       regenerate images/keymap.svg from the keymap"
    echo "  firmware          build old_prototype_{left,right}.uf2 (left = + strata)"
    echo "  firmware atlas    BLE firmware for the PCB; ADS1220=1 adds the trackpoints"
    echo ""
  '';
}
