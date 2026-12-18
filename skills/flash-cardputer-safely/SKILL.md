---
name: flash-cardputer-safely
description: Identify, build, provision, and flash M5 Cardputer ADV devices without swapping identities or skipping emulator gates. Use when a Cardputer is connected, COM ports change, firmware must be uploaded, NVS must be provisioned, Albie or Julien/Juju must be selected, or the user asks to flash or catch up a device.
---

# Flash Cardputer Safely

For identification without a build, provision, or flash request, use
`../identify-cardputer-device/SKILL.md` and stop there. The release and emulator
gates below apply to firmware mutation, not to a read-only identity lookup.

## Hard gates

1. Run `$emulate-cardputer-contracts` first.
2. List serial devices and identify the MAC. Do not select by remembered COM port alone.
3. Map only known identities:
   - Albie: `28:84:85:76:a4:94` (Papa's former hardware, since 2026-11-23), environment `cardputer-adv`.
   - Julien/Juju: `28:84:85:75:5e:fc`, environment `juju`.
   - Papa: `b8:1f:3f:6f:5d:08` (new hardware since 2026-12-17), environment `papa`.
4. Stop on an unknown or ambiguous MAC.
5. Compile the exact environment before upload.
6. Upload only to the currently resolved port and require all esptool hashes to verify.
   Flash only with `pio run -e <env> -t upload --upload-port <port>`: it first saves the device's settings
   (NVS: chat login, Wi-Fi, alarms, outbox) to `~/Backups/cardputer-nvs/<name>/`, and blocks the flash if it
   can't. A raw `esptool write_flash` skips that backup. To move a broken device's identity onto another:
   `esptool.py --chip esp32s3 --port <port> write_flash 0x9000 <backup>.bin`, then flash its build.
7. Provision NVS only from the private credential source; never print or commit secrets.
8. Never claim powered-runtime success from upload output.

Use `scripts/resolve-device.ps1` for identity resolution. Read [references/flash-protocol.md](references/flash-protocol.md) before changing partitions or provisioning.
