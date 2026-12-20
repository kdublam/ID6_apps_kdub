# USB installation investigation

## NBT Evo and EntryNav2

The full-screen NBT Evo library includes an App Updates worker. Its new package format installs selected missing full-screen plugins and updates existing ones while retaining the current diagnostic gateway configuration. The bundle is signed and bound to the installed full-screen renderer, firmware framework and panel. The initial installation of the library uses the v0.8.0 desktop installer over ENET. Install the updated library before using the release USB packs, since they use the release public key and renderer version embedded in that installer. A matching USB package can then add supported menus from **My Vehicle → ID6 App Updates → Install new apps**. Remove the flash drive after the operation finishes and restart iDrive.

The original NBT iDrive 4 USB-assisted SSH activation and the CIC encoded script installer are platform-specific. The NBT Evo USB package must not be substituted for a BMW software or map update. On EntryNav2 a USB installer would require its own installed update component. No stock USB app-install entry point has been demonstrated for either platform.

## Emulator evidence

The stock NBT Evo 007_051_002 firmware's removable-media service implements mounting and ejecting removable devices. The investigated executable and script records did not contain the CIC `copie_scr.sh` trigger. This search is not proof of absence from every firmware variant.

The stock and the configured IDEmu profiles exposed the same removable-media services. The configured profile enabled `REMOTE_HMI`, `A4A` and `A4A_REMOTE_APPS` and had the application plugins staged. Neither profile emulates a physical USB host controller.

The actual ARM/QNX updater accepted a signed two-app full-screen test bundle in a disposable QNX4 disk fixture. BoostDeck and SportDeck were installed into the fixture, the gateway configuration was copied and the repeated install found no remaining new apps. The test used a temporary signing key and dummy firmware/renderer hashes to isolate the transaction from physical head-unit software. The package validation and write path also passed host tests. USB device insertion and actual vehicle behavior remain to be tested.

## Package creation

The package builder accepts the staged desktop installer payload, firmware profiles, a sequence number and the matching RSA-3072 signing key. It selects the generated panel resources and emits `ID6Apps.update`. The signing key must match the public key already installed in the library. See `source/fullscreen/native/usb/package_fullscreen.py --help` for arguments and available app names.
