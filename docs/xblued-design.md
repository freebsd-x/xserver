# xblued — FreeBSD-X's own Bluetooth daemon (design)

Status (2026-12-20): phases 1 and 2 built and run on the iMac's Broadcom adapter (found,
paired and reconnected a QCY-T13); A2DP sound to it played from a test program, the
desktop's own output written. Name: **xblued** (chosen by the user); starts at boot.

## 1. Why

On FreeBSD the Bluetooth stack is in the kernel (netgraph: `ng_ubt` → `ng_hci`
→ `ng_l2cap` → sockets) plus a handful of small root tools: `hccontrol`
(send one HCI command), `hcsecd` (answers PIN/link-key requests), `sdpd` /
`sdpcontrol` (service discovery), `bthidd` / `bthidcontrol` (HID). There is no
daemon that owns the adapter for a desktop: scanning with names and signal
strength, pairing with a prompt, remembering devices, reconnecting them, and
telling the UI what changed.

FreeBSD-X's `com.freebsdx.Bluetooth` service (`src/bluetooth_service.cc`)
currently shells out to those tools. That has three hard limits:

1. **No Secure Simple Pairing (SSP).** FreeBSD's headers define only the
   legacy PIN commands, and `hcsecd` only answers PIN and link-key requests.
   Since Bluetooth 2.1 (2007) devices expect SSP (IO capability exchange,
   "Just Works" or numeric comparison). Most current keyboards, mice and
   headsets can't pair at all, or only through legacy fallbacks.
2. **The compositor can't do it.** HCI commands that change the adapter need
   root (`NG_BTSOCKET_HCI_RAW_PRIVILEGED`); the compositor runs as uid 1001.
3. **No events.** Shelling out gives a snapshot; the UI never hears that a
   device connected, dropped, or asked for a pairing confirmation.

Same pattern as xsessiond replacing seatd: one small root daemon that owns the
hardware, an unprivileged compositor that asks it, a UI that's told what
happened.

## 2. This machine (2026-12-09)

- Adapter: Intel Wireless 8265 (USB 8087:0a2b). It needs firmware loaded by
  `iwmbtfw` before it shows up as `ubt0`. `/etc/devd/iwmbtfw.conf` already
  runs that on attach, but the firmware package **`iwmbt-firmware` is not
  installed**, so today there is no Bluetooth device at all.
- Kernel: `ng_ubt`, `ng_hci`, `ng_bluetooth` loaded. `/dev/uinput` exists
  (for injecting HID devices as evdev, phase 3).
- Nothing Bluetooth is enabled in rc.conf (no hcsecd/sdpd/bthidd).

## 3. Goals / non-goals

Goals
- One root daemon owns every local adapter (`ubtN`) through raw HCI sockets.
- Pairing done properly: SSP (Just Works, numeric comparison, passkey) plus
  legacy PIN for old devices; link keys stored by xblued (replaces hcsecd).
- Device database: paired devices, names, class, last seen, auto-reconnect.
- HID: Bluetooth keyboards and mice as real evdev devices via `/dev/uinput`,
  so libinput in the compositor sees them like USB ones (replaces bthidd).
- Events pushed to the compositor; it relays them to the shell as the
  existing `DeviceFound` / `DeviceChanged` broadcasts.
- Keep the existing XBus `BluetoothOpcode` API; only its backend changes.

Non-goals (for now)
- Bluetooth Low Energy beyond what HID needs (phase 4 investigates).
- Audio: phases 5 and 6 below (headset playback, then its microphone),
  asked for by the user on 2026-12-20.
- Serving profiles to other devices (we're a central/host only).

## 4. Shape

```
xshell ──XBus──▶ compositor (uid 1001) ──/var/run/xblued.sock──▶ xblued (root)
                 BluetoothService                                 │
                                                       raw HCI socket per ubtN
                                                       L2CAP sockets (HID)
                                                       /dev/uinput (HID → evdev)
                                                       /var/db/xblued/ (keys, devices)
```

- Separate daemon, not part of xsessiond: Bluetooth is not seat/session state,
  it has its own lifetime (radio on before login, devices reconnect without
  a session), and a bug in it must not take the console down with it.
- Wire protocol: same framing as xsessiond (AF_UNIX SOCK_SEQPACKET, MSG_EOR,
  fixed header + fields, push messages with serial 0). Shared code where it
  fits.
- Who may talk to it: the compositor (peer credentials: uid 1001 and the
  freebsdx binary), plus root for tooling. Apps never reach it directly; the
  compositor keeps its existing sandbox checks.

## 5. Protocol (draft)

Requests: `Hello` (caps), `GetAdapters`, `SetPowered`, `StartDiscovery` /
`StopDiscovery`, `ListDevices`, `Pair`, `CancelPair`, `ConfirmPairing`
(yes/no, for numeric comparison), `EnterPasskey`, `Connect`, `Disconnect`,
`Forget`.

Pushes (serial 0): `AdapterChanged`, `DeviceFound` (addr, name, class, RSSI),
`DeviceChanged` (paired/connected), `PairingRequest` (kind + 6-digit number),
`PairingDone` (ok / reason).

## 6. HCI work xblued does itself

- Startup per adapter: `Reset`, read features, `Write_Simple_Pairing_Mode=1`,
  event mask with the SSP events, class of device, local name, scan enable.
- Discovery: `Inquiry` with RSSI/extended results, then `Remote_Name_Request`
  per new device.
- Pairing: `Authentication_Requested` on a connection; answer
  `IO_Capability_Request`, `User_Confirmation_Request`,
  `User_Passkey_Request`, `Link_Key_Request`, `PIN_Code_Request`; store the key
  from `Link_Key_Notification`. The SSP opcodes/events aren't in FreeBSD's
  `ng_hci.h`, so xblued defines them itself (from the Bluetooth Core spec).
- Packet building/parsing is pure code with unit tests; only a thin layer
  touches the socket (like `SeatController` / `SeatOps` in xsessiond).

## 7. Phases

0. **Adapter up (needs root, the user):** `pkg install iwmbt-firmware`, then
   replug/reboot so devd loads the firmware; `ubt0` appears; `hccontrol -n
   ubt0hci read_bd_addr` works.
1. **Daemon + adapter + discovery:** xblued skeleton (socket, rc.d, peer check),
   adapter power, discovery with names/RSSI, device DB; compositor
   `BluetoothService` talks to xblued instead of `hccontrol`. Fake-HCI smoke
   test (socketpair standing in for the raw socket), unit tests for packets.
2. **Pairing:** SSP + legacy PIN, link-key store, shell prompt for numeric
   comparison; hcsecd no longer needed.
3. **HID:** SDP query for the HID descriptor, L2CAP control/interrupt
   channels, reports → `/dev/uinput`; reconnect on boot/wake; bthidd no
   longer needed.
4. **LE investigation:** what FreeBSD 15's stack supports for LE HID.
5. **Headset playback (A2DP source).** The laptop *sends* the sound (the
   headset is the A2DP sink): an OSS playback device apps play into (a
   virtual_oss-style loopback, or our own cuse device) → SBC encoder →
   AVDTP media channel over L2CAP. Pieces: SDP lookup of the headset's A2DP
   sink, AVDTP signalling (discover, get capabilities, set configuration,
   open, start, suspend), SBC encoding (libsbc or our own; bitpool chosen
   from the headset's capabilities), AVRCP basics (volume, play/pause from
   the headset's buttons). The shell's sound outputs list gains the
   headset, chosen like any output; it switches back when the headset goes.
   Live test: music from the Music app in the headset, volume from its
   buttons, unplug/replug (off/on) without the app noticing.
6. **Headset microphone (HFP, audio gateway role).** Large, and it may not
   be possible on this stack: the microphone needs a SCO/eSCO voice link,
   and on a USB adapter that runs over isochronous transfers. Steps, each
   one a go/no-go:
   a. *Investigate first:* does FreeBSD 15's `ng_ubt` carry SCO over the
      Intel 8265's isochronous endpoints, and does `ng_hci` pass SCO data
      through the raw socket? A small probe that opens a SCO link to the
      headset and counts packets each way. If not, the work is in the kernel
      (ng_ubt isoc + an SCO socket) — a separate decision with the user.
   b. HFP signalling over RFCOMM (AT commands: service level connection,
      codec negotiation CVSD / mSBC, volume, call buttons).
   c. Voice audio: CVSD (8 kHz) or mSBC (16 kHz) ↔ PCM, exposed as an OSS
      recording device (and playback, since HFP replaces A2DP while the
      microphone is in use, as on every OS).
   d. The Assistant (Super+H) and any app recording pick it as the input;
      the shell's sound panel shows it.
   Live test: Super+H dictation through the headset's microphone.

Each phase ends with a live test on this laptop.

## 8. Risks

- Kernel stack limits: SSP events must pass the raw socket filter and
  `ng_hci` must forward them unchanged (expected: it passes unknown events
  up). Checked first in phase 2.
- Intel 8265 firmware quirks (the adapter resets after the firmware load).
- LE support in FreeBSD 15's `ng_hci`/`ng_l2cap` may be too thin for LE HID.

## 9. Decided

- Name: **xblued**. Starts at boot (rc.d `xblued`, `REQUIRE: DAEMON`,
  `BEFORE: freebsdx`), so devices can reconnect before anyone logs in.

## 10. Phase 1 as built

- `include/xserver/hci.h`: HCI command builders and event parsers (inquiry
  results in all three forms, EIR names, remote names, command complete /
  status), address parsing, class of device → kind.
- `include/xserver/xblued_adapter.h`: the `Adapter` state machine (one command
  in flight, 2 s command timeout, discovery, name lookups after discovery with
  a 10 s timeout each, power, losing the adapter) and the paired-device
  database format.
- `daemons/xblued/xblued.cc`: socket, peer check (root or an allowed
  compositor binary, `XBLUED_COMPOSITOR`), `bt_devopen` + an all-events filter,
  retry every 3 s until the adapter exists, atomic database writes, clean stop
  on SIGTERM. Test mode: `XBLUED_FAKE_HCI_FD`.
- `src/xblued_client.cc`: client used by the compositor and the smoke test.
- Compositor: `BluetoothService` sends GetState / SetEnabled / Scan / StopScan /
  ListDevices / Forget to xblued and turns its DeviceFound pushes into XBus
  broadcasts (background thread, second connection). Without xblued it falls
  back to the old hccontrol path; Pair / Connect / Disconnect stay there until
  phases 2–3.
- Install: `sudo sh scripts/xblued-install.sh` (binary, rc.d, rc.conf,
  `/var/db/xblued`).
- Tests: `xserver_xblued_test` (16 unit tests: packet layouts, malformed input,
  bring-up order, discovery + names, cancel, refusal, power, timeouts, losing
  the adapter, database) and `xblued smoke` (the real daemon with the test as
  the controller: bring-up, state, database, discovery with EIR and remote
  names, forget, power, adapter loss, non-compositor refused, clean stop).

Not yet: power state isn't remembered across restarts; the real adapter is
untested (phase 0).

## 11. Phase 2 as built (2026-12-20)

- Bring-up: reset, address, local features, buffer sizes, then the kernel's HCI node is
  marked initialized again (`SIOC_HCI_RAW_NODE_INIT`: a reset leaves `ng_hci` "not ready"
  and it refuses every L2CAP connection); inquiry mode 1 (RSSI: the Broadcom drops some
  extended results), the 2.1 event mask, Secure Simple Pairing on, class, name, scans.
- `Pair` / `Connect` / `Disconnect`: create the ACL link (after a name request that holds
  one, retrying "connection already exists"), authenticate, encrypt. Pairing answers as a
  device with no input or output (Just Works), PIN 0000 for legacy ones; only for the
  device asked for; anything else asking is refused and no key is kept from it. Connect
  gives a key it has; Pair asks for a new one.
- Keys in the device list (`address, class, name, key:type`, mode 0600 from the start).
- Pushes `DeviceChanged` and `PairingDone`; the compositor's Connect/Disconnect/Pair go to
  xblued. `XBLUED_TRACE=1` logs command opcodes and event codes (never parameters).

## 12. Sound: A2DP (2026-12-20)

Not in xblued: the compositor (uid 1001) opens the L2CAP channels itself (`ng_btsocket`
asks no privilege for them), so the root daemon never parses what a remote device sends.
xblued's part is the link and its key.

- `include/xserver/sbc.h`: our SBC encoder (8 subbands; all modes); checked against
  ffmpeg's decoder (47–68 dB SNR, unity gain).
- `include/xserver/avdtp.h`: AVDTP source signalling and RTP media packets.
- `src/a2dp_source.cc`: one stream: set-up, then PCM from a socket encoded and sent; the
  sink's suspend/resume/close answered; resampling if its rate isn't the mixer's.
- `src/bluetooth_audio.cc`: a paired audio device that connects gets a stream; while it
  plays, AudioService's default output is it (`bt:<address>`), then back.
- Next: the T13 reconnecting itself (incoming links), AVRCP volume, the output in the UI;
  then HFP for the microphone (RFCOMM, SCO).

## 13. Phase 3 as built: keyboards and mice (2026-12-30)

Classic Bluetooth (HID over L2CAP). Tested with a stand-in device; not yet with a real one.

- `include/xserver/hid_events.h`: reports to input events, by the device's own report
  descriptor (libusbhid); `hid_sdp.h`: that descriptor out of its service record. Pure, and
  tested with random bytes.
- `daemons/xblued/hid_link.h`: a process for each device, `xblued --input`: root only to open
  `/dev/uinput`, then nobody, then in capability mode before the first report is read. The
  root daemon, which holds the link keys, never reads what a device sends (the descriptor
  passes through it, as bytes to keep). A keyboard and a mouse in one get a device each.
- `daemons/xblued/hid_host.h`: listens on the two HID channels. Paired from Settings, we
  connect; later the device does by itself. Taken only from a paired device, and only once the
  link is encrypted (`Adapter::secure` asks for it): a connection in a keyboard's name, with
  no pairing, was how others were typed into (CVE-2023-45866).
- Kept beside the device list: `hid-<address>`, the report descriptor.
- Since xblued runs from boot, a paired keyboard works at the sign-in screen.
- Forgetting a device now ends its link too.

- To a keyboard we say that we've a screen: the six digits to type on it (`PairingCode`, or a
  made-up PIN for one from before 2.1) are shown in Settings and the Bluetooth panel. The
  rest pair as with a device with no screen, "Just Works", or 0000.

Not yet: mice that wait to be called instead of calling; Low
Energy, which most new mice are (phase 4; the iMac's adapter is 2.1 and has none).
