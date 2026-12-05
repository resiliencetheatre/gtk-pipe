# GTK Pipe

GTK Pipe is a small, live, two-way webcam and microphone link for Linux. It
uses GTK 3 for one start/stop window and GStreamer RTP streams over UDP. Short
UTF-8 text messages use a third UDP channel. Run the
same program on both computers; each peer sends to and listens on the same three
ports.

The UDP traffic is **not encrypted or authenticated**. Anyone able to observe
the path can read the text and recover the audio and video. For secrecy, carry
all three UDP ports through an encrypted UDP-capable tunnel or proxy, such as
WireGuard, and give GTK Pipe the peer's tunnel address. Do not expose the ports
directly to the public Internet. The program does not perform NAT traversal.

This tool was AI generated between Aug 26 04:44:37 2026 and Aug 26 11:29:29 2026.

Humans were used only in specification and testing.


## Debian 13 dependencies and build

On each Debian 13 (Trixie) host:

```sh
sudo apt update
sudo apt install build-essential pkg-config libgtk-3-dev \
  libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev \
  gstreamer1.0-plugins-base gstreamer1.0-plugins-good \
  gstreamer1.0-plugins-bad gstreamer1.0-gtk3 gstreamer1.0-tools
make
make check
```

The development packages provide the C headers and libraries. The plugin
packages provide webcam/audio handling, UDP/RTP, VP8, Opus, and the GTK video
sink. `gstreamer1.0-tools` provides `gst-inspect-1.0`, used by `make check`.

## Install for the current GNOME user

Install the binary, GNOME application launcher, and application icon for the
current user:

```sh
make install
```

No `sudo` is needed. By default, the files are installed as:

```text
~/.local/bin/gtk-pipe
~/.local/share/applications/gtk-pipe.desktop
~/.local/share/icons/hicolor/scalable/apps/gtk-pipe.svg
```

GTK Pipe should then appear in GNOME's application overview. Search for
**GTK Pipe** to start it, or right-click the result and select **Pin to Dash**.
The default launcher starts with `127.0.0.1` in the peer field; replace that
address in the window with the numeric IPv4 or IPv6 address of the other
computer.

To make a destination address the launcher's default, edit the installed
desktop entry:

```sh
nano ~/.local/share/applications/gtk-pipe.desktop
```

Change its `Exec` line from:

```ini
Exec=gtk-pipe
```

to, for example:

```ini
Exec=gtk-pipe --peer 192.168.1.20
```

Other command-line settings may be added to the same line. For a peer reached
through WireGuard, with a fixed local bind address and site name, this could be:

```ini
Exec=gtk-pipe --peer 10.10.0.2 --bind 10.10.0.1 --site-name Studio-A
```

Use the other computer's address on each machine. GNOME normally notices the
saved desktop-entry change automatically; close and reopen the application
overview if an already-open view still shows the old launcher. A later
`make install` replaces the installed desktop entry with the repository's
`gtk-pipe.desktop`. To keep a default in future installs, make the same `Exec`
change in that source file before installing.

To remove the user installation:

```sh
make uninstall
```

## Use on two computers

Assume computer A is `192.168.1.10` and computer B is `192.168.1.20`.

On A:

```sh
./gtk-pipe --peer 192.168.1.20
```

Use `--site-name` to identify the sender in the bottom-left overlay embedded in
the outgoing video. The overlay has the form
`HH:MM:SS DD.MM.YYYY SITE_NAME`; the machine hostname is used when the
option is omitted.

```sh
./gtk-pipe --peer 192.168.1.20 --site-name Studio-A
```

To play a local WAV sound when the incoming-stream notice appears, pass its
path with `--notification-sound`. Duplicate stream notifications do not replay
the sound while the notice remains visible.

```sh
./gtk-pipe --peer 192.168.1.20 --notification-sound ./incoming-stream.wav
```

On B:

```sh
./gtk-pipe --peer 192.168.1.10
```

By default, the three receiving sockets listen on all local addresses, as in
previous versions. Use `--bind IP` to restrict all receiving listeners to one
numeric local IPv4 or IPv6 address. For example, to receive only through a
WireGuard address:

```sh
./gtk-pipe --peer 10.10.0.2 --bind 10.10.0.1
```

When a tunnel or proxy limits application UDP payloads, use `--rtp-mtu` to
limit outgoing VP8 RTP packets. The value is the complete RTP UDP payload size,
including its headers; it is not an IP interface MTU. For hsmproxy configured
with `max_payload = 1100`, start GTK Pipe on both peers with:

```sh
./gtk-pipe --peer 10.0.0.14 --bind 10.0.0.10 --rtp-mtu 1100
```

The default is 1400 bytes, preserving the previous behavior. This option
limits video packetization; audio remains on its existing Opus packetization.

The bind address and peer address must use the same address family.

Allow inbound UDP ports 5000, 5002, and 5004 in each host firewall. The text
channel starts immediately, independently of the media stream. A green dot by
the peer address means another GTK Pipe instance has answered a recent UDP
heartbeat. Enter sends a message, as does the **Send** button, even before the
media stream starts.

Click **Start stream** on both to exchange webcam video and microphone audio.
The remote picture appears in the window and remote audio plays through the
default output. The window starts 640 pixels wide but can be narrowed; received
video scales down while retaining its aspect ratio. A 160×120 preview of the
local camera appears over the upper-right corner of the incoming video. It uses
the same camera capture as transmission rather than opening the webcam a second
time. Headphones avoid acoustic feedback.

By default, a **quality** slider is displayed to the right of the picture. At
startup GTK Pipe reads the camera's native modes through its V4L2
or libcamera provider and offers at most four settings: two from the low end
and two from the high end. Each slider
stop is a resolution/frame-rate pair reported by the camera. Moving toward
higher video quality raises the VP8 target bitrate from 100 kbit/s to 2 Mbit/s
and the Opus bitrate from 8 kbit/s to 64 kbit/s.
The current resolution and frame rate are printed below the picture. The
control may be changed before starting or while streaming; an active GStreamer
pipeline renegotiates immediately. Pass `--disable-controls` to hide the slider
and values and use the middle discovered quality setting.

```sh
./gtk-pipe --peer 192.168.1.20 --disable-controls
```

### Echo cancellation

Echo cancellation is enabled by default to remove decoded remote audio from
microphone capture when using speakers. It uses GStreamer's WebRTC echo
canceller with moderate noise suppression and a high-pass filter; automatic
gain control is left disabled. Pass `--disable-echo-cancellation` to use the
unprocessed audio path with headphones, as a fallback, or when the required
`webrtcdsp` elements are unavailable.

```sh
./gtk-pipe --peer 192.168.1.20 --disable-echo-cancellation
```

### Video delay and missing audio

The media pipeline uses GStreamer's system clock so an audio device clock
stall cannot stop video timestamps. The local preview and remote video can
start while the audio receiver is still waiting for its first packet.

If video works but the peer cannot hear you, check that the audio server
has selected the intended microphone and that its input meter responds.
A quiet room still produces capture buffers, and Opus discontinuous
transmission is disabled. If a GStreamer trace shows no buffers reaching
the first audio converter, investigate microphone capture on the sending
host. That converter runs before echo cancellation and RTP encoding.

## UFW firewall

If UFW is active, permit the three default UDP ports on each host:

```sh
sudo ufw allow 5000/udp comment 'gtk-pipe video'
sudo ufw allow 5002/udp comment 'gtk-pipe audio'
sudo ufw allow 5004/udp comment 'gtk-pipe text'
sudo ufw status numbered
```

These generic rules do not assume a particular peer address, tunnel technology,
network interface, or proxy arrangement. Apply them on both hosts. If the
deployment has stable peer addresses or a dedicated tunnel interface, the
administrator may choose narrower source- or interface-specific rules.

If UFW is not enabled yet, ensure remote administration such as SSH is allowed
before running `sudo ufw enable`, to avoid locking yourself out. Opening a port
does not encrypt it; UFW access rules and an encrypted tunnel serve different
purposes.

Use `--video-port PORT`, `--audio-port PORT`, and `--text-port PORT` on both
peers to change ports.
Only numeric IPv4 and IPv6 addresses are accepted. At roughly 600 kbit/s video
plus 32 kbit/s audio, actual network use is normally under 1 Mbit/s per peer,
but scenes with motion and protocol overhead vary.

## Design

- VP8 video is RTP payload type 96; Opus audio is RTP payload type 97.
- The outgoing VP8 picture embeds the sender's local time, date, and site name.
- UTF-8 text is sent as one datagram per message on UDP port 5004, with a
  maximum encoded size of 1024 bytes.
- The text channel is available while media is stopped. It sends a heartbeat
  every two seconds and marks the peer reachable after a GTK Pipe `PING` or
  `PONG`; the indicator returns to gray after six seconds without a response.
- Starting and stopping media also sends `STREAM_STARTED` and `STREAM_END`
  control datagrams. A remote stop tears down the local stream and displays a
  red `remote disconnected` notice for ten seconds or until media is started.
- Separate UDP ports make firewall rules and troubleshooting straightforward.
- A 120 ms RTP jitter buffer trades a little delay for smoother playback.
- Start creates media capture, transmit, receive, and playback. Stop releases
  the camera, microphone, media sockets, and audio output while leaving text
  messaging and peer detection active.
- UDP/RTP provides no delivery guarantee. Packet loss may cause temporary
  glitches or a missing text message, which is expected for this minimal
  real-time design. Text messages are neither acknowledged nor retransmitted.

The UI and build style follow the native C/GTK3/GStreamer approach used by the
[VisualPTT project](https://github.com/resiliencetheatre/visualptt), while the
transport is live RTP/UDP instead of completed files.


## Optional SmartCard-HSM secure mode

Standalone operation and the **GTK Pipe** GNOME launcher work as before. The
additional **GTK Pipe Secure** launcher opens a provisioned hsmproxy profile.
Install the separately built `hsmproxy` binary on your desktop session's PATH,
then run:

```sh
gtk-pipe --secure
# Or select the profile directly and skip the file dialog:
gtk-pipe --secure --ini-file /etc/hsmproxy/site-a.ini
# The older combined spelling remains supported:
gtk-pipe --secure-config /etc/hsmproxy/site-a.ini
# An explicit executable path is supported:
gtk-pipe --secure --ini-file /etc/hsmproxy/site-a.ini \
  --hsmproxy /usr/local/bin/hsmproxy
```

This requires hsmproxy with the HSPUI1 supervision interface. It is launched as
an unprivileged child; do not launch another manual proxy for the same profile.
The profile supplies existing card/reader selection, public keys, independently
verified peer pin, tunnel endpoints, and ports. Use absolute paths in profiles.
Provisioning, SO-PIN operations, and trust enrollment remain administrative tasks.

The window discovers the configured card before enabling PIN entry. Press
**Activate** and enter its user PIN. PINs are never saved, passed in arguments,
or retried automatically. Low/final-attempt and blocked-PIN warnings appear when
the card provider supplies them. Card detection, verified local identity,
established tunnel, and the remote GTK Pipe heartbeat are separate indicators.
The compact security panel places Activate/Deactivate, Reload, and Profile beside
the profile name, with a current security-state sentence below. During card
discovery, PIN verification, or connection setup, the first button reads Cancel.
Small transparent card, tunnel, and identity icons appear in that order beside
the application status at the bottom. Each uses the supplied crossed/checked SVG pair: red
means unavailable or not yet verified, black means detected (card), established
(tunnel), or verified (identity). Hover for the current status; the same status
is available to screen readers. Errors and PIN warnings remain visible as text.
Connection details and counters are hidden. Icons are embedded in the executable
so both local builds and installed launchers use the same artwork.

Text and media controls require the secure tunnel. **Stop stream** keeps text
and the tunnel; **Deactivate** ends this application's backend/login
session. After disconnect or failure, select **Activate** to
resume discovery and enter a fresh PIN. **Profile** is available when the
old backend has exited. The red card icon indicates monitoring is inactive while
no backend is running. Closing the window closes the backend too.

**Reload** requests rekey. This first version stops media whenever it
observes forwarding become unavailable, including rekey; press Start stream
after the secure connection returns. Capture never restarts automatically after
an observed interruption. A very short rekey may finish between snapshots.

Secure mode fixes application bind/peer addresses to `127.0.0.1`/`127.0.0.2` and
uses backend-provided ports and the negotiated video RTP MTU. Do not combine it
with address, port, or RTP-MTU overrides. Oversize text is rejected locally.
Measure audio datagrams against the payload budget as well. A camera is optional
for secure-mode card management and text; media requires a supported camera.

Host firewall rules must block direct plaintext application traffic on physical
interfaces and permit the configured encrypted tunnel traffic. Secure mode never
falls back to standalone operation. The original standalone mode remains an
explicit independent choice.

`make install` installs both desktop entries. To give the secure entry a fixed
profile and prevent the chooser, change its Exec line to
`gtk-pipe --secure --ini-file /etc/hsmproxy/site-a.ini`.
If hsmproxy is outside PATH, include `--hsmproxy /absolute/path/to/hsmproxy`.
Neither build nor installation requires the hsmproxy source checkout.

### Frontend tests

`make check` also checks strict HSPUI1 snapshot parsing. `make check-ui` uses
Python 3 and GTK3 `broadwayd` to create an isolated headless display and run PIN,
reconnect, error, timeout, and teardown tests against a test-only fake backend.
No real card, camera, or peer is used. Test fixtures are never installed.
Real-card two-host testing, including packet sizes and card removal during media,
is a separate acceptance step.

`make check-ui-sanitize` runs the same controller and application-gating tests
under AddressSanitizer and UndefinedBehaviorSanitizer (GTK leak detection is
disabled for toolkit/global allocations). The application test uses a synthetic
video source to check capture teardown, alongside standalone text, negotiated
video MTU, and text-size enforcement. Backend-error delivery is tested against
immediate child exit as well as normal shutdown.
