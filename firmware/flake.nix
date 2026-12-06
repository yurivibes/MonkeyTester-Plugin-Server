# Esp32-Server — Nix flake
#
#   nix develop                          # ESP-IDF devshell (both toolchains,
#                                        # MDNS_COMPONENT_DIR set)
#
# Hermetic firmware builds (no network during the build):
#   nix build .#firmware-c3-release       # ESP32-C3
#   nix build .#firmware-c3-release-test  # ESP32-C3 + MT control (docs/mt-control.md)
#   nix build .#firmware-esp32-release    # classic ESP32
#   nix build .#firmware-esp32-release-test
#
# The server's Wi-Fi network is set at BUILD time (no provisioning in v1).
# Flake evaluation is pure, so pass it through the environment with
# --impure (it ends up in the Nix store, readable by local users):
#   SERVER_WIFI_SSID=MyNet SERVER_WIFI_PASSWORD=secret \
#     nix build --impure .#firmware-c3-release-test
# Without --impure (or with the variables unset) the server has no network.
#
# Flash + monitor (board attached; ESP_PORT, default /dev/ttyUSB0):
#   nix run .#flash-c3-release        (and -c3-release-test, -esp32-release, ...)
#   SERVER_FIRMWARE=./result-server nix run .#flash-c3-release-test   (flash an --impure build)
#   nix run .#monitor
#
# Host unit tests (registry, history, JSON, MT rules, MQTT codec + broker):
#   nix build .#host-tests            (or test/host/run.sh; also in `nix flake check`)

{
  description = "Esp32-Server: ESP32/ESP32-C3 server collecting Esp32-Sensor readings (ESP-IDF, C)";

  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixos-25.11";

    # ESP-IDF + Xtensa/RISC-V toolchains + esptool, packaged for Nix.
    # https://github.com/mirrexagon/nixpkgs-esp-dev
    esp-dev.url = "github:mirrexagon/nixpkgs-esp-dev";
    esp-dev.inputs.nixpkgs.follows = "nixpkgs";

    flake-utils.url = "github:numtide/flake-utils";
  };

  outputs =
    { self, nixpkgs, esp-dev, flake-utils }:
    flake-utils.lib.eachSystem [ "x86_64-linux" "aarch64-linux" ] (
      system:
      let
        # esptool depends on python `ecdsa`, whose test suite has a flaky
        # multithreading test in the nix sandbox; build-time dependency
        # only, so skip its tests (same as the Esp32-Sensor flake).
        skipFlakyEcdsaCheck = final: prev:
          let
            ecdsa = prev.python3Packages.ecdsa.overrideAttrs
              (old: { doCheck = false; });
          in
          {
            pythonPackages = prev.pythonPackages // { inherit ecdsa; };
            python3Packages = prev.python3Packages // { inherit ecdsa; };
            python3 = prev.python3 // { pkgs = prev.python3.pkgs // { inherit ecdsa; }; };
          };

        pkgs = import nixpkgs {
          inherit system;
          overlays = [ skipFlakyEcdsaCheck esp-dev.overlays.default ];
          config.permittedInsecurePackages = [ "python3.13-ecdsa-0.19.1" ];
        };

        # ESP-IDF v5.5.x, two toolchain variants of the same source.
        espIdfXtensa = pkgs.esp-idf-xtensa; # classic ESP32 (Xtensa)
        espIdfRiscv  = pkgs.esp-idf-riscv;  # ESP32-C3 (RISC-V)

        targetToIdf = target:
          if target == "esp32c3" then espIdfRiscv
          else espIdfXtensa;

        # espressif/mdns (esp-protocols): a managed component in IDF 5.x,
        # vendored here because the build is offline.
        espProtocols = pkgs.fetchFromGitHub {
          owner = "espressif";
          repo = "esp-protocols";
          rev = "mdns-v1.9.1";
          hash = "sha256-cCgTG1PzkCh7LbTbUxeJP0idnI771Vsl5G2/89gVAN0=";
        };
        mdnsComponent = "${espProtocols}/components/mdns";

        # Tracked files only: `git add` new files before `nix build`.
        src = pkgs.lib.cleanSource ./.;

        # Build-time Wi-Fi (empty in pure evaluation).
        wifiSsid = builtins.getEnv "SERVER_WIFI_SSID";
        wifiPassword = builtins.getEnv "SERVER_WIFI_PASSWORD";

        # Build-time static addressing overrides (empty = keep the Kconfig
        # default: 192.168.125.20/24, gw .1, dns .9). SERVER_STATIC_IP=dhcp
        # builds a server that uses DHCP instead.
        staticIp = builtins.getEnv "SERVER_STATIC_IP";
        staticNetmask = builtins.getEnv "SERVER_STATIC_NETMASK";
        staticGateway = builtins.getEnv "SERVER_STATIC_GATEWAY";
        staticDns = builtins.getEnv "SERVER_STATIC_DNS";

        # target: "esp32" | "esp32c3". testMode: CONFIG_MT_CONTROL
        # (serial test control, docs/mt-control.md).
        buildFirmware = target: testMode:
          let
            chip = if target == "esp32c3" then "c3" else "esp32";
          in
          pkgs.stdenv.mkDerivation {
            pname = "esp32-server-${chip}-release${if testMode then "-test" else ""}";
            version = "0.1.0";

            inherit src;

            buildInputs = [ (targetToIdf target) ];

            phases = [ "buildPhase" ];
            dontUseCmakeConfigure = true;
            dontUseNinjaBuild = true;

            MDNS_COMPONENT_DIR = mdnsComponent;
            SERVER_WIFI_SSID = wifiSsid;
            SERVER_WIFI_PASSWORD = wifiPassword;
            SERVER_STATIC_IP = staticIp;
            SERVER_STATIC_NETMASK = staticNetmask;
            SERVER_STATIC_GATEWAY = staticGateway;
            SERVER_STATIC_DNS = staticDns;

            buildPhase = ''
              cp -r ${src}/* .
              chmod -R +w .

              mkdir -p temp-home
              export HOME="$(readlink -f temp-home)"

              # Fully offline / hermetic.
              export IDF_COMPONENT_MANAGER=0

              idf.py --preview set-target ${target}

              # Kconfig string escaping: \ and ".
              kesc() { printf '%s' "$1" | sed -e 's/\\/\\\\/g' -e 's/"/\\"/g'; }
              printf 'CONFIG_WIFI_SSID="%s"\n' "$(kesc "$SERVER_WIFI_SSID")" >> sdkconfig
              printf 'CONFIG_WIFI_PASSWORD="%s"\n' "$(kesc "$SERVER_WIFI_PASSWORD")" >> sdkconfig
              # Static addressing: only overrides that are set.
              if [ "$SERVER_STATIC_IP" = "dhcp" ]; then
                echo 'CONFIG_WIFI_STATIC_IP=""' >> sdkconfig
              elif [ -n "$SERVER_STATIC_IP" ]; then
                printf 'CONFIG_WIFI_STATIC_IP="%s"\n' "$(kesc "$SERVER_STATIC_IP")" >> sdkconfig
              fi
              [ -z "$SERVER_STATIC_NETMASK" ] || printf 'CONFIG_WIFI_STATIC_NETMASK="%s"\n' "$(kesc "$SERVER_STATIC_NETMASK")" >> sdkconfig
              [ -z "$SERVER_STATIC_GATEWAY" ] || printf 'CONFIG_WIFI_STATIC_GATEWAY="%s"\n' "$(kesc "$SERVER_STATIC_GATEWAY")" >> sdkconfig
              [ -z "$SERVER_STATIC_DNS" ] || printf 'CONFIG_WIFI_STATIC_DNS="%s"\n' "$(kesc "$SERVER_STATIC_DNS")" >> sdkconfig
              # Test builds: MT control + the MQTT broker (listen + 2 loopback
              # wake sockets + up to 8 clients + 2 pending connections on top
              # of httpd's 10 sockets).
              ${if testMode then "echo 'CONFIG_MT_CONTROL=y' >> sdkconfig; echo 'CONFIG_LWIP_MAX_SOCKETS=24' >> sdkconfig" else ""}
              idf.py build

              mkdir $out
              cp -r build $out/build
              cp sdkconfig $out/
            '';
          };

        firmware = {
          firmware-c3-release         = buildFirmware "esp32c3" false;
          firmware-c3-release-test    = buildFirmware "esp32c3" true;
          firmware-esp32-release      = buildFirmware "esp32" false;
          firmware-esp32-release-test = buildFirmware "esp32" true;
        };

        # Host unit tests (pure C, no ESP-IDF).
        hostTests = pkgs.stdenv.mkDerivation {
          pname = "esp32-server-host-tests";
          version = "0.1.0";
          inherit src;
          phases = [ "buildPhase" ];
          buildPhase = ''
            cp -r ${src}/* .
            chmod -R +w .
            bash test/host/run.sh | tee test-output.txt
            mkdir -p $out
            cp test-output.txt $out/
          '';
        };

        # Flash a built firmware (esptool, args from flasher_args.json).
        makeFlash = name: fw: idf: pkgs.writeShellApplication {
          inherit name;
          runtimeInputs = [ idf pkgs.jq ];
          text = ''
            set -e
            # SERVER_FIRMWARE: flash another build of the same chip instead
            # (e.g. one built with --impure and SERVER_WIFI_SSID).
            cd "''${SERVER_FIRMWARE:-${fw}}/build"
            PORT="''${ESP_PORT:-/dev/ttyUSB0}"

            chip=$(jq -r '.extra_esptool_args.chip' flasher_args.json)
            before=$(jq -r '.extra_esptool_args.before' flasher_args.json)
            after=$(jq -r '.extra_esptool_args.after' flasher_args.json)
            stub=$(jq -r '.extra_esptool_args.stub' flasher_args.json)

            flash_pairs=()
            while read -r addr file; do
              flash_pairs+=("$addr" "$file")
            done < <(jq -r '.flash_files | to_entries[] | "\(.key) \(.value)"' flasher_args.json)

            global_args=()
            if [ "$stub" = "false" ]; then
              global_args+=(--no-stub)
            fi

            echo "Flashing ${name} to $PORT ..."
            ${idf}/python-env/bin/python3 -m esptool "''${global_args[@]}" -p "$PORT" \
              --chip "$chip" --before "$before" --after "$after" \
              write_flash "''${flash_pairs[@]}"
          '';
        };

        # Flake apps must be { type = "app"; program = ...; }.
        mkApp = name: drv: {
          type = "app";
          program = "${drv}/bin/${name}";
        };

        flashApp = chip: variant: idf:
          let name = "flash-${chip}-${variant}";
          in mkApp name (makeFlash name firmware."firmware-${chip}-${variant}" idf);

        monitorDrv = pkgs.writeShellApplication {
          name = "monitor";
          runtimeInputs = [ espIdfXtensa pkgs.cmake ];
          text = ''
            PORT="''${ESP_PORT:-/dev/ttyUSB0}"
            echo "Monitoring $PORT (Ctrl-] to exit) ..."
            ${espIdfXtensa}/python-env/bin/python3 ${espIdfXtensa}/tools/idf_monitor.py -p "$PORT" "$@"
          '';
        };
      in
      {
        packages = firmware // {
          default = firmware.firmware-c3-release-test;
          host-tests = hostTests;
        };

        apps = {
          flash-c3-release         = flashApp "c3" "release" espIdfRiscv;
          flash-c3-release-test    = flashApp "c3" "release-test" espIdfRiscv;
          flash-esp32-release      = flashApp "esp32" "release" espIdfXtensa;
          flash-esp32-release-test = flashApp "esp32" "release-test" espIdfXtensa;
          monitor = mkApp "monitor" monitorDrv;
        };

        devShells.default = pkgs.mkShell {
          name = "esp32-server-shell";
          buildInputs = [ espIdfXtensa espIdfRiscv ];
          MDNS_COMPONENT_DIR = mdnsComponent;
          IDF_COMPONENT_MANAGER = "0";
        };

        checks = {
          host-tests = hostTests;
          firmware-c3-release-test = firmware.firmware-c3-release-test;
        };
      }
    );
}
