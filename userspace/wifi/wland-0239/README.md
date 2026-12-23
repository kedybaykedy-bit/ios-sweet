# wland 0239: the Wi-Fi + cellular boot daemon

`/var/local/bin/wland` on the phone (launchd `org.ios-sweet.wland`, `wland auto` at boot) is built from this
patch stack, not from `userspace/wifi/patches/`:

- 0001-0004: the last stack with working Wi-Fi (board rails/MSA/BDF, kernel-programmed WLAN SMMU stream,
  cellular QMI client, reentrant QRTR send).
- 0005 fast scan (active wildcard probe, 40/110 ms dwell, scan requests answered from a list under 30 s old),
  0006 fresh list (rescan every 20 s while not joined and the display is lit),
  0007 once-per-boot guard keyed on `kern.bootsessionuuid` (the old boottime-seconds key repeated across boots).
- 0008 (= userspace/wifi/patches/0005, 2026-11-09): the IPA steps for the kernel's cellular data path (xnu 0192-0194):
  record 7 (votes, SMMU, ipa_config) -> PAS 15 `ipa_fws` -> record 8 (GSI/commands/LAN RX) -> SMP2P "ipa" -> record 9.
  Inactive unless the kernel has `sweetipa=1` ("ipa: no answer from the kernel for step 7", data path off).
- 0009 (iOS 26, 2026-11-19): doorbell repeat (APCS IPC bit 12 again every <= 5 ms for 3 s after each glink send;
  `WLAND_NORING=1` off) and a SERVREG_NOTIFIER client: 20 s after the modem's notifier appears, if no WLFW, ask the
  state of `msm/modem/wlan_pd` (REGISTER_LISTENER) and request RESTART_PD once (`/var/local/servreg.off`,
  `WLAND_NO_PDRESTART`, `WLAND_SERVREG_MS`).

- 0010 (iOS 26, 2026-11-23): the kernel bridge's QRTR client ports 0x4100..0x417f (128, was 64), together with xnu 2018
  (CBQ_MAX_CLIENTS 128): the Mav20 CommCenter filled 64 clients (QMI_ERR_CLIENT_IDS_EXHAUSTED -> NAS ATCS_TIMEOUT).

- 0011 (iOS 26 Wi-Fi test, 2026-11-23): pd-mapper holds its "kernel/elf_loader" answer until the modem announces QMI
  service 0x47 (iOS 16 order: 0x47, then the question, then the wlanmdsp.mbn read), 30 s cap; `WLAND_PDM_NOHOLD=1` off.

- 0012 (2026-11-24, v2): modem DIAG reader for the modem's own F3 debug messages over QRTR (Linux diagfwd_socket):
  wland serves DIAG service 0x1001 for the modem's instances (control 0, command 1, data 4, dci-command 5, dci 8) at
  ports 0x50-0x54, answers the control client with feature mask / real-time mode / all-F3-enabled mask, decodes HDLC +
  DIAG_EXT_MSG_F (0x79; QShrink 0x92/0x99/0x9c logged as hashes for qdsp6m.qdb). (v1 used glink DIAG/DIAG_CNTL: the
  modem acked the opens but never opened its end.) Off unless `/var/local/diag.on` exists. Output `/var/local/diag.log`
  (32 MiB cap; ON THE PHONE ONLY: may hold identifiers, never copy it into git); elf loader / user PD / WLAN / RFS lines
  are echoed to wland.log as "diag: ...". Workflow compiles diag.c when present.
  v3: the modem itself serves 0x1001 (instance word 1) and never wrote to ours -> wland is also its client: HDLC
  commands 0x00 (version) + 0x7d/5 (all real-time F3 masks) from port 0x51; answers/messages decoded there.
  v4: also our control packets to that server (word 1 = version 1 / instance 0?), and our servers announced twice:
  0x50-0x54 with the raw word = id, 0x58-0x5c with version 1 / instance id.

- 0013 (2026-12-23): rmtfs keys its 2 MB hyp_assign buffer file (`/var/local/fw/rmtfs/.buffer`) on
  `kern.bootsessionuuid` instead of `kern.boottime` seconds: the fake clock restarts at the same epoch every boot
  (~35 s), so the old key matched the previous boot's record and skipped this boot's hyp_assign; the modem then died
  `ERR-FATAL` ~50 ms after the first rmtfs read on some boots. File format is `<uuid> <pa>` now (an old-format file
  simply forces a fresh assign).

- 0014 (2026-12-23, diagnostics/experiments, defaults unchanged): pd-mapper logs who asked, txn/offset, the
  kernel/elf_loader client port and a failed qrtr_send; `WLAND_PDM_PDR=1` also answers modemr.jsn's
  `tms/pdr_enabled` -> `msm/modem/root_pd` (180) (default: 0 domains as on iOS 16); `WLAND_PDM_DATA="V D"` sets
  service_data_valid (V) and service_data (D, hex) of the kernel/elf_loader entry (default 0 0 as modemuw.jsn).

Build: workflow `sweet-wifi-0239` (`.github/workflows/wifi-0239.yml`, manual dispatch). Tested 2026-11-09: Wi-Fi
list instant after the radio warms up, SIM works (binary sha256 5eb59683...).

`userspace/wifi/patches/` (0001-0018 + sensors 0021/0022) builds the ADSP speaker + sensors daemon
(`wland-0225` path, `wland adsp`), whose `auto` mode is not used for Wi-Fi.
