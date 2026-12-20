# Changelog

All notable changes to the `apollo-ps2` project will be documented in this file. This project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]()

---

## [v2.5.0](https://github.com/bucanero/apollo-ps2/releases/tag/v2.5.0) - 2026-12-25

### Added

* LAN Save Sharing (Network Tools): copy saves between Apollo apps on the same network (PS2, PS3, PS4, PSP, Vita and Dreamcast)
  - "LAN Save Sharing: Start host mode" shares this system's PS2 and PS1 saves (Memory Cards, virtual memory cards and saves on USB) with the other Apollo apps, and shows the host's IP address
  - "LAN Save Sharing: Connect to a host" finds the hosts on the network, and lists the host's PS2 and PS1 saves to download, like the Online Database
* UDPFS server as a storage source (`udpfs:/`): open and copy saves on a PC running `udpfsd`, over the network
  - The server IP is read from `mc0:/SYS-CONF/UDPFSCONFIG.DAT` (or `mc1:`), or the server is found by broadcast
* External Saves source picker: new `Auto-detect` option (the default) in "External Saves Source"
  - External Saves asks which source to open: USB Storage, Host, Apollo Disc, MX4SIO SD card or UDPFS server
  - Refresh (`SQUARE`) asks again, and the source in use is shown next to the save count (e.g. `12 Saves (mass:/)`)
* Apollo Patch Engine v3.0.2
  - Python: `int.from_bytes()` and `int.to_bytes()` support the `'big'` byte order, and `from_bytes()` reads values larger than 64 bits
  - Fix MicroPython slices with very large bounds, `int.to_bytes()` with length `0`, and `zlib` running out of memory on large data
  - Files that fail to write (e.g. a full drive) are reported as an error, instead of a success
  - Fix Python error handling, which could crash the app (misaligned `setjmp` buffers)

### Fixed

* Memory Card saves exported to `.zip` had every file stored as an empty folder
* External Saves showed the saves from the folder the app was started from (e.g. `host:`) when the selected source wasn't available (no USB drive, or MX4SIO with a Memory Card in slot 2)

### Misc

* Add missing translation strings (LAN Save Sharing, FTP Server, Settings, `Auto-detect`, UDPFS, `Update Application Data`)
* Video Mode: `Auto` is now shown as `Auto-detect`, translated like the other settings

---

## [v2.0.0](https://github.com/bucanero/apollo-ps2/releases/tag/v2.0.0) - 2026-12-12

### Added

* Localization: English, Japanese, French, Spanish, German, Italian, Dutch, Portuguese and Russian
  - Follows the console's language (System Configuration)
  - Translations are built into the app; a `lang_xx.po` file in `mass:/APOLLO/DATA/` overrides the built-in one
  - Translation template: `docs/translate.po`
* Local Web Server (needs the PS2 Network Adapter and DHCP; the server runs until OK is pressed)
  - Memory Card saves: "Start local Web Server" in Bulk Save Management lists the saves in a browser, with their icons, to download as `.PSU` (PS2), `.MCS` (PS1) or a signed `.PSV` (both), and imports `.PSU`/`.PSV`/`.MAX`/`.CBS`/`.XPS`/`.SPS`/`.MCS`/`.PSX` files uploaded from the browser
  - USB saves: the same, with `.PSU`/`.PSV`/`.MAX`/`.CBS`/`.XPS`/`.MCS`/`.PSX`/`.VMC` files as they are
  - Network Tools: "Local Web Server (full system access)" browses and downloads files from `mc0:`, `mc1:`, `mass:` and the MX4SIO SD card
* FTP Server backup
  - Set the server in Settings > `Set FTP Server URL` (e.g. `ftp://user:pass@192.168.1.10/`)
  - Upload a save with "Upload save backup to FTP", or several at once with "Upload selected Saves to FTP" (Bulk Save Management)
  - The `FTP Server` menu lists the uploaded saves, to download and restore them like the Saves Database
* On-screen keyboard
  - Used to type URLs and other text, like on the other Apollo platforms
  - Network Tools: "URL link Downloader" downloads a file (http, https, ftp, ftps) to the root of a storage device
* Saves Database
  - Press `Select` to show only PS1 or only PS2 saves (the filter is shown in the title)
  - Settings > `Change Online Database URL`: use a custom Online Database (leave it empty to go back to the default one)

### Fixed

* Network
  - The console could hang after a few minutes with the network up (the main loop starved the network threads)
  - DHCP is started once the network link is up, and waits up to 30 seconds for a lease, so slow routers get an address
* Saves Database: no icon is shown when the save's icon download fails
* PS1 saves on a Memory Card or USB drive show their own icon in the save details

### Misc

* Upgraded to PS2SDK v2.0.0 and SDL 2.32.10 (patched for PAL video mode)
* Text is drawn from a single font texture (atlas)

---

## [v1.5.0](https://github.com/bucanero/apollo-ps2/releases/tag/v1.5.0) - 2026-11-28

### Added

* Network support
  - Online Database: browse and download saves over the PS2 Network Adapter (or a Slim PS2), on a network with DHCP
  - The network is only started when a download is needed
* Check for Updates (Settings)
  - Checks GitHub for a newer release and shows the result
  - Downloads the update (`apollo-ps2.zip`) to `mass:/APOLLO/`
* Debug Log is now an on/off setting, saved with the other settings
  - While on, Apollo logs to `mass:/apollo.log` from start-up, adding to the file (a new log starts when the option is turned on)
* Saves Database (formerly Online Database)
  - Offline databases on `cdfs:/APOLLO/` (Apollo disc), `mass:/APOLLO/` or `host:/APOLLO/`
  - Choose the source: every database found is listed with the Online Database, to pick one
  - Import downloaded saves straight to a Memory Card, or copy them to storage
  - Press `Triangle` on a save to see its full description
* Apollo disc image (`apollo-ps2.iso`)
  - Boots Apollo, with the offline saves database and all the PS1/PS2 save patches: works without a network connection or USB drive
  - PS2 master disc layout: PS2 logo and master disc sectors (disc ID `APOL-99999`), made with [ps2-master-patcher](https://github.com/bucanero/ps2-master-patcher)
* Built-in save patches
  - The PS1/PS2 save patches are built into the application, no USB drive needed
  - Temporary files are kept in RAM when no USB drive is available
* Python save patches ([MicroPython](https://micropython.org/))
  - For saves that need custom decryption, checksums or edits
  - Python modules are built in, or loaded from `mass:/APOLLO/DATA/python/` or `cdfs:/APOLLO/PATCHES/python/`
* Memory Card dump and restore
  - Dump PS2 Memory Cards to `.PS2` (with ECC) or raw `.VMC` images, and PS1 Memory Cards to `.MCR`
  - Write a PS2 Memory Card image back to a Memory Card
* Apply cheat codes and hex edit save files inside PS1 and PS2 VMC images
* Copy protection: lock or unlock PS2 saves on Memory Cards and PS2 VMC images
  - Select the option, then `Apply Changes`
  - Locked saves are tagged in the save list
* Japanese save titles (Shift-JIS)
  - Drawn with the PS2 BIOS font (`rom0:KROM`), no extra files needed
  - Half-width katakana are shown as full-width
  - Optional font for full coverage (rarer kanji, symbols): `mass:/APOLLO/DATA/FONT.OTF`
* 3D save icons: PS2 save icons are rendered from their 3D model, lit and coloured with the save's `icon.sys` settings
* MX4SIO support: SD card adapter in Memory Card slot 2
  - Select `mx4sio:/` as the `External Saves Source` (Settings) to manage the saves and VMC images on the SD card
  - The driver is only loaded when the MX4SIO source is used, and not if a Memory Card is in slot 2
  - While it's loaded, Memory Card slot 2 (`mc1:`) isn't available until Apollo is restarted

### Fixed

* Copy-protected PS2 saves were missing from the Memory Card save list
* Crash when cancelling the Memory Card selection after changing or deleting a save
* Crash when listing a Memory Card or VMC with a save whose `icon.sys` has an invalid title line break (e.g. No One Lives Forever)
* Japanese titles are sorted after the Latin ones (they were listed before `Bulk Save Management`)
* Save import
  - Damaged or truncated saves are rejected (CRC/checksum and size checks) instead of creating a broken save
  - `.MAX`: the last file of some saves was cut off
  - Short or invalid PS1 save files (`.PSV`, `.MCS`, `.PSX`) are rejected instead of being read past their end
  - PS2 saves can't be imported to a PS1 Memory Card
* Long text stays inside the screen: details views wrap their lines, and long names in the code lists are shortened

### Misc

* `Apply Changes` is the first option of every save, like on the other Apollo platforms
* Updated Apollo Patch Engine to v3.0.0
* Background music player moved to the EE
* The GitHub Actions workflow builds the Apollo disc image on tags and manual runs

---

## [v1.0.2](https://github.com/bucanero/apollo-ps2/releases/tag/v1.0.2) - 2024-12-24

### Added

* Support additional PS2 save formats when importing to PS2 VMCs
  - Import to VMC - New supported formats: `.MAX`, `.CBS`, `.XPS`, `.SPS`
* Add support to load an offline save database (from `cdfs:/`, `mass:/`)
  - Note: requires `mass` drive to be available to unzip save files

### Fixed

* Solve issue when exporting PS1 saves from memory cards

## [v1.0.0](https://github.com/bucanero/apollo-ps2/releases/tag/v1.0.0) - 2024-12-07

### Added

* Delete PS2 saves (MemCard and VMC images)
* PS1 MemCard support
  - List, import, export, and delete PS1 saves
  - Import - Supported formats: `.MCS`, `.PSV`, `.PSX`, `.PS1`, `.MCB`, `.PDA`
  - Export - Supported formats: `.MCS`, `.PSV`, `.PSX`
* Manage PS1 Virtual Memory Card images (VMC)
  - Supports `.VMC` and external formats (`.MCR`, `.VMP`, `.BIN`, `.VM1`, `.GME`, `.VGS`, `.SRM`, `.MCD`)
  - List, import, export, and delete PS1 saves inside VMC images
  - Import - Supported formats: `.MCS`, `.PSV`, `.PSX`, `.PS1`, `.MCB`, `.PDA`
  - Export - Supported formats: `.MCS`, `.PSV`, `.PSX`
* Sort saves by Type (Settings)
* Execute `BOOT.ELF` on app exit
  - `mc?:/BOOT/BOOT.ELF`
  - `mc0:/B?DATA-SYSTEM/BOOT.ELF`
  - `mass:/BOOT/BOOT.ELF`

### Fixed

* Fixed GUI color rendering issue

### Misc

* Updated Apollo Patch Engine to v1.1.2
  - Fixed SW Code search bug when bytes are not found
  - Improve code parsing
  - Fix SW Code Type D issue with `CRLF` line breaks
  - Improve SW Code type 3 (add Subtypes `3/7/B/F`)
  - Improve SW code type 4 (add Subtypes `4/5/6/C/D/E`)
  - BSD scripts
    + BSD script command `aes_cbc(key, iv)`
    + Change `compress` and `decompress` command syntax
    + `decompress(offset, wbits)`
    + `compress(offset)`

---

## [v0.7.0](https://github.com/bucanero/apollo-ps2/releases/tag/v0.7.0) - 2024-02-03

### Added

* Manage PS2 Virtual Memory Card images (VMC)
  * Supports ECC and non-ECC images (`.PS2`, `.VM2`, `.BIN`, `.VMC`)
  * List, import, and export PS2 saves inside VMC images
  * Import - Supported formats: `.PSU`, `.PSV`
  * Export - Supported formats: `.PSU`, `.PSV`

### Fixed

* Fix saving Settings when `mc0:/APOLLO-99PS2/` doesn't exist

### Misc

* Updated Apollo Patch Engine to v0.7.0
  - Add host callbacks (username, system name, wlan mac, psid, account id)
  - Add `murmu3_32`, `jhash`, `jenkins_oaat`, `lookup3_little2` hash functions
  - Add `camellia_ecb` encryption
  - Add MGS5 decryption (PS3/PS4)
  - Add Monster Hunter 2G/3rd PSP decryption
  - Add RGG Studio decryption (PS4)
  - Add Castlevania:LoS checksum
  - Add Dead Rising checksum
  - Add Rockstar checksum
  - Fix SaveWizard Code Type C
  - Fix `right()` on little-endian platforms

---

## [v0.6.0](https://github.com/bucanero/apollo-ps2/releases/tag/v0.6.0) - 2023-07-29

First public release.

### Added

* Save-game listing (from MC, USB, CD, Host)
* Import saves (in PSU, PSV, MAX, CBS, XPS, SPS formats) to PS2 memcards
* Export and backup memcard saves (to PSU, PSV, CBS, ZIP formats)
* Save-game patching (with SaveWizard / GameGenie codes or BSD scripts)
* Save-data hex editing

### Notes

* Limitations
  * No network features
  * No PS1 save-game support
