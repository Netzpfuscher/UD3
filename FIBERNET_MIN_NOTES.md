# Fibernet, MIN and firmware update: notes

Reference notes from debugging the UD3 + Fibernet + Teslaterm chain (December 2026). The same file is in the UD3
repository root and the Teslaterm repository root.

## MIN: transport frames vs. plain frames

- MIN has two kinds of app frames:
  - **Transport frames** have bit `0x80` set in the id byte and a 4-byte sequence number. They are ACKed and resent.
  - **Plain frames** have no sequence number and are fire-and-forget (`min_send_frame`).
- **Teslaterm** sends every app frame as a transport frame (`MINTransceiver.enqueueFrame` → `min_id | 0x80`). Its only plain frames are RESET and ACK, and min.c handles those before the application handler.
- **Fibernet** sends its own frames as plain frames with `min_send_frame`. That covers EVENT (40), ALARM (41) and DEBUG (42), and the socket and terminal frames of its FLASH command.
- **Forwarding through Fibernet:**
  - UDP → UART: host transport frames are forwarded unchanged.
  - Host plain frames are decoded and re-sent as plain frames (`FiberComms.c`, `min_application_handler`).
  - UART → UDP: UD3 transport frames are forwarded unchanged.
- **Consequence:** the UD3 can tell Fibernet's own frames from host frames by the transport bit. min.c sets `min_rx_frame_is_transport` before every `min_application_handler()` call. Without `TRANSPORT_PROTOCOL` it is always true.

## UD3 MIN handshake gate (tsk_min.c, `min_application_handler`)

- **Gate:** until a host has done the MIN handshake, the UD3 drops **transport** frames and answers with `CMD_HELLO_REQUIRED` (`0x13`). Handshake control commands (`MIN_ID_COMMAND`) are the exception.
- **Plain frames always get through.** Fibernet never does the handshake, and it needs two things before any host is connected:
  - **Startup:** Fibernet sends `MIN_ID_EVENT` + `EVENT_GET_INFO` (`0x01`) every 100 ms and only starts its network (UDP, FTP, discovery) once the UD3 answers. If the gate drops that request, Fibernet stays in its ID phase forever, and the coil can't be reached over the network.
  - **FLASH (firmware update over FTP):** see below.
- **When the handshake resets:** if the last socket closes, the UD3 resets the handshake. A host that releases its connection leaves the UD3 un-handshaked.
- **Side effect:** other tools that send plain app frames, through Fibernet or over USB, also pass the gate. Teslaterm doesn't. Other tools (UD3-node, scripts) weren't checked.

## How Fibernet puts the UD3 into its bootloader (FTP `FLASH`, `CMD_boot` in TTerm_cmd.c)

1. Fibernet sends a plain `MIN_ID_SOCKET` (13) frame, `"\x00\x01" "loader\0"`: socket 0 connected, info "loader".
2. It sends a plain frame on id 0 (socket 0 terminal data): `"\x03\r\nbootloader\r\n"` (Ctrl-C, then the CLI command `bootloader`). The UD3 runs `Bootloadable_Load()` and restarts into the Cypress UART bootloader.
3. It waits 3 s, sets `UART_bootloader = pdTRUE` (raw UART), and runs the Cypress bootloader host with the .cyacd file.
4. The result is written to `/UD3_flash.log`. The FTP command itself always answers `211 Finished`.

All of this happens without a handshake, which is why the gate must let plain frames through.

## Fibernet FTP server (FTP.c): observed behaviour

- **Connections:**
  - Active mode only: data connections come from Fibernet port 20, and PASV is refused.
  - Occasionally it answers `550 couldn't open data socket`; retrying works.
  - Commands on one control connection are handled one after another.
  - `QUIT` answers with a 504 joke reply.
- **Transfers:**
  - The data socket has a 1 s send/receive timeout. **RETR** gets cut off at random points and still answers `226`, so a download can't be trusted without comparing its length.
  - **STOR** delivered complete files in every test (300–400 KB in 2–3 s). STOR answers 150 before the data socket is open.
  - `LIST` gives exact file sizes. Use it to check an upload.
- **FLASH:**
  - It runs `CMD_boot` synchronously and always answers `211 Finished`, even when the flash failed.
  - `/UD3_flash.log` is created with `FA_CREATE_ALWAYS` and has size 0 until it is closed.
  - The log has these lines:
    - `Opened CYACD, found silicon ID: …`
    - `Opened connection res: N blVer: …`
    - `Parse res: 0 row: N` / `Programm res: 0 row: N`
    - a final line, either `Finished with no errors` or an error (`Unknown error: N`, `The detected device does not match the desired device`, …).
- **Firmware bugs noted (not fixed):**
  - `CMD_boot(handle, &argCount, args)` passes a pointer as the argument count.
  - The two `min_send_frame` calls in `CMD_boot` use `sizeof` of string literals. The first includes the trailing NUL, the second happens to be exactly the right length.

## Fibernet SD bootloader (PIC32_SD_BL.X)

- At every start it flashes `/boot.hex` if the file verifies. The application then renames it to `bootDone.hex`. The rename fails if `bootDone.hex` already exists, so delete that first.
- **Hex file limits:**
  - Every line must end in CRLF (`THEX_verifyChecksum`).
  - `f_gets(buff, 2048)` reads into a 64-byte buffer, so a hex line may have at most 61 characters (25 data bytes). Longer lines overflow it.
  - Only record types 0, 1 and 4 are accepted.
- **Addresses:** the app region is `0x1D000000`–`0x1D03C000`. No end record is required.

## Teslaterm side (FibernetFTP.ts, FirmwareUpdater.ts)

- **Upload:** Teslaterm checks the image and sends it with CRLF lines only. It checks the stored size with LIST, reads the file back to compare, and uploads again if needed.
- **Flash:**
  1. Delete the old `UD3_flash.log` (no flash if that fails).
  2. Send `FLASH`.
  3. Read the log until its size matches and the last line is a known result line.
  4. If the bootloader answered and the flash failed, try once more.
  5. Otherwise check whether the UD3 still runs its old firmware.
- **Order matters:** Teslaterm releases its own UD3 connection before `FLASH`. After that the UD3 has no handshake, so `FLASH` only works because Fibernet's plain frames pass the gate.
- **Fibernet firmware:** Teslaterm deletes `bootDone.hex`, uploads `boot.hex` with the same checks, then restarts. Afterwards it checks that `boot.hex` is gone and `bootDone.hex` has the right size.
