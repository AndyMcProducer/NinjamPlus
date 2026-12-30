# Changelog

## v0.12.4 - 2026-12-30

### Multi-Channel Layout

- Keep the CH, - and + labels readable after adding channels, instead of turning into "...".
- Keep Auto-Tune beside the Ch1 name instead of moving it up next to the channel buttons.
- Keep Ch1 at full size with its VST button. Adding a second channel used to hide that button.
- Make added channels thinner, and put the I/O button under the mono/stereo button when there is more than one channel.
- Stop the CPU text from covering the channel buttons.

### CPU Spikes with Spread Outputs

- Decode each player's audio in small steps instead of up to 2.5 seconds at once. This removes large jumps in audio load that could show up as CPU spikes on some outputs.
- Fix leftover Opus data being decoded as audio when a player's data ran short.

## v0.12.3 - 2026-12-27

### Camera Sync After Reconnecting

- Restart camera sync automatically when you rejoin the same server with the same name. Before, sync stayed off until the camera button was clicked again, even though the camera kept working.
- Show a warning on the video page when camera sync is off, instead of leaving old green lights on.
- Ask for the video page to be reopened when your NINJAM name has changed.

## v0.12.2 - 2026-12-26

### Lower CPU Use in the Main Window

- Redraw meters, the interval bar and player strips only where something changed, instead of redrawing them in full about 33 times a second.
- Scale the skin photo once per window size instead of on every redraw.
- Load skin picker previews in the background, so the first preview no longer pauses the app.

### OBS Scene and Cameras

- Update the OBS camera scene faster when people join or leave, without reloading the other cameras.
- Play the local camera without the added sync delay.

### Fixes

- Linux standalone: the interface now follows the window when it is resized or maximised.
- macOS: fix app packaging so the standalone can be signed.

## v0.12.1 - 2026-12-23

### Hidden Messages Replace the Control Channel

- Send all NINJAMplus control data as private messages between NINJAMplus users on servers without side signals. NINJAM channels now carry audio only.
- Move multichannel audio to channel 1 and voice to channel 2, so servers with three channels fit normal audio, multichannel, and voice together.
- On two-channel servers, voice and multichannel take turns on channel 1. Turning voice on pauses multichannel and keeps the normal mix on channel 0.
- Servers that allow one channel no longer carry control data in the audio channel. Camera timing there needs the video room connection.

### Camera Sync and Connection Fixes

- Fall back to interval timing when this computer cannot reach the NTP servers.
- Correct a camera delay when three measurements in a row agree that it moved by more than 200 ms.
- Recheck the NTP clock every ten minutes and straight after the system clock changes.
- Keep both UDP and TLS relays in VDO TURN Mode and Mobile Hotspot Mode, and apply relay settings to OBS camera views.
- Say when the video page must be reopened for a connection mode change to apply.

## v0.11.0.5 - 2026-09-25

### Hidden Sync Transport Fallbacks for Vanilla Servers

- Fall back to transports that never surface in vanilla ReaNINJAM chat when the server drops SIDE_SIGNAL or cannot host the hidden control channel: interval-channel smuggle under the NJS4 fourcc, then private messages between confirmed NINJAMplus peers.
- Smuggle sync signals through the audio channel (index 0) under the sync fourcc on servers that only allow one local channel; servers relay unknown fourccs transparently and vanilla clients discard unknown interval payloads silently.
- Relay signals as targeted PRIVMSG only to peers confirmed to run this client, so vanilla users are never sent sync payloads and cannot display them.
- Ignore our own chat-relay echo, honour the optional target filter on chat-relayed signals, and swallow every prefixed relay line so sync payloads never render in the chat window.
- Route chat-relayed sync signals through the same interval pipeline as side signals, labelled CHAT in the sync diagnostics.

## v0.11.0.4 - 2026-09-07

- Calculate each VDO camera buffer from NTP capture time and the matching audio interval playback boundary.
- Restart synchronization for all VDO users on BPM changes, rejecting old recordings and duplicate tempo resets.
- Add an NTP online clock, optional system chat logs, and beat-sized camera offset controls.

- Preserve the calculated VDO delay during helper refresh instead of briefly setting it to zero, which discarded valid buffered video and forced a full refill. Cold-start and helper-reload validation: [test results](docs/vdo-startup-refresh-fix-2026-09-07.md).

## v0.10.0.1 - 2026-08-01

### Dedicated Control Transport and VDO Sync Fixes

- Reserve NINJAM channel index 0 for legacy Vorbis audio so NJ+ metadata cannot interrupt audio playback in ReaNINJAM or Jamtaba.
- Advertise a hidden NJ+ control carrier on channel index 1 and subscribe only to peers that advertise that carrier, restoring multichannel discovery without touching legacy-client channel state.
- Keep voice on channel index 2 and start hidden Opus multichannel lanes at channel index 3.
- Route VDO room announcements, interval timing tags, transport probes, timing changes, and other NJ+ sync data through the dedicated control carrier.
- Share VDO rooms across localhost, loopback, LAN, hostname, and public-address aliases without publishing a sender's local or server IP address.

## v0.9.13.9 - 2026-07-30

### Jamtaba Audio Glitch Fix

- Only subscribe to the hidden control carrier (ch1) for known NINJAMplus peers. Previously the subscription was applied unconditionally to all remote users, causing server-side stream resets that glitched audio from legacy clients like Jamtaba and ReaNINJAM.

## v0.9.13.8 - 2026-07-29

### Ableton Chat Focus Fix

- Restore keyboard focus after Ableton activates the plug-in window so the first click into docked or pop-out chat is ready for typing.

## v0.9.13.6 - 2026-07-26

### ReaNINJAM and GUI Close/Open Fix

- Keep NINJAMplus control and Opus lanes hidden from legacy/ReaNINJAM channel lists while preserving raw sync subscriptions for NINJAMplus peers.
- Restore ReaNINJAM-compatible Vorbis audio routing, including voice fallback when a server only allows two channels.
- Re-layout the local mixer when the connected server channel limit changes so unavailable Voice strips are not shown.
- Reduce master chord timeline spam by requiring stronger confidence before publishing detected chords.
- Keep VDO room and timing sync on hidden control transport where available, and add a low-cost Video Room activity pulse.
- Preserve DAW sync state across GUI close/open paths and avoid the recent CPU-spike regression.

## v0.9.13.4 - 2026-07-19

### Integrated from AndyMcProducer/release

- Build macOS Standalone, AU, and VST3 artifacts as universal `x86_64`/`arm64` binaries, with a default Intel deployment target of macOS 10.13.
- Upgrade GitHub checkout and artifact-download actions to v5.
- Split local macOS and Linux build helpers into `build-macos.sh` and `build-linux.sh`.

### Build hardening

- Preserve caller-supplied macOS deployment targets and architecture lists instead of hiding and overriding them with `INTERNAL` CMake cache entries.
- Validate both architecture slices in every macOS CI and release executable.
- Anchor local build cleanup to the repository directory, support an explicit `NINJAM_BUILD_DIR`, and retain `build.sh` as a compatibility wrapper.
- Allow Linux developers to skip automatic Debian/Ubuntu dependency installation with `NINJAM_SKIP_SYSTEM_DEPS=1`.

### Session fixes included in v0.9.13.3

- Preserve the default 720p30 quality selection through the NinjamPlus helper into VDO.Ninja.
- Use `mfr=30` rather than a fixed `fps=30` camera request, allowing unsupported capture modes to fall back without `OverconstrainedError`.
- Send one canonical per-stream `setBufferDelay` command instead of invalid UUID and unsupported target variants that could also change the global buffer.
- Add regression tests for quality propagation and targeted buffer routing.

### Validation performed

- Six deterministic helper tests pass.
- Combined functional, Linux, Windows, and macOS CI jobs pass; Windows also passes strict pluginval validation.
- CI verifies the packaged macOS Standalone, AU, and VST3 executables each contain both `x86_64` and `arm64` slices.
- Live video started at 1280x720 around 2.1 Mbps without camera constraint errors.
- Live remote video delay remained stable at approximately one 30 fps frame with no UUID/stream-routing errors.
- TURN/UDP cellular impairment testing held the fixed NINJAM timing target with 9.2 ms p95 scheduling error overall and 10.2 ms after recovery.

### Outstanding validation

- Smoke-test the universal build on physical Intel macOS 10.13 hardware and on Apple Silicon. CI proves compilation and architecture contents, but not runtime behavior on the oldest supported OS.
