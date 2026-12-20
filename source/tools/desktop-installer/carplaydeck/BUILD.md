# CarPlayDeck build inputs

The desktop installer embeds the verified NBT Evo v1.5.3 archive and the three optional HUD payloads. The cluster-map and extended patches are applied to source tag v1.5.3 (19a21c8). Build with clang and ld.lld using its build.sh, then package the HUD-only plugin files and platform-specific runtime files. The cluster-map inputs are from commit 360572755656c74386e4183b3b9db6c973ccd0b5. The extended inputs use the v0.9.1-beta ARM binaries and the matching driver fingerprints. The EntryNav2 bridge and menu were cross-compiled with ARM GCC 4.7 and the EntryNav2 2.15 runtime interfaces; entrynav-menu.patch contains the menu resource changes. See the CarPlayDeck license files for the applicable notices.

Only one Evo guidance sender is active at a time. The standard HUD menu remains available on supported Evo systems; maps and extended guidance are enabled by the matching firmware and selected in the menu. EntryNav2 uses its separate Linux MOST protocol.
