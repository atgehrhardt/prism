# Troubleshooting

## General

### Forgotten Credentials
If you forgot your credentials to the web UI, try this.

@tabs{
  @tab{General | ```bash
    prism --creds {new-username} {new-password}
    ```
  }
  @tab{AppImage | ```bash
    ./prism.AppImage --creds {new-username} {new-password}
    ```
  }
  @tab{Flatpak | ```bash
    flatpak run --command=prism dev.lizardbyte.app.Prism --creds {new-username} {new-password}
    ```
  }
}

> [!TIP]
> Remember to replace `{new-username}` and `{new-password}` with your new credentials.
> Do not include the curly braces.

### Unusual Mouse Behavior
If you experience unusual mouse behavior, try attaching a physical mouse to the Prism host.

### Web UI Access
Can't access the web UI?

1. Check firewall rules.

### Controller works on Steam but not in games

Headless Steam runs with existing physical controller device nodes hidden so the controller
created for the streaming client receives the first game-controller slot. Check the headless
log for the isolation line and confirm that `bwrap` is installed:

```bash
command -v bwrap
grep 'isolating host controller' ~/.local/state/prism-headless.log | tail
```

Mirror and virtual-display modes continue to expose the host's normal controller devices.

### Network performance test

For real-time game streaming the most important characteristic of the network
path between server and client is not pure bandwidth but rather stability and
consistency (low latency with low variance, minimal or no packet loss).

The network can be tested using the multi-platform tool [iPerf3](https://iperf.fr).

On the Prism host `iperf3` is started in server mode:

```bash
iperf3 -s
```

On the client device iperf3 is asked to perform a 60-second UDP test in a reverse
direction (from server to client) at a given bitrate (e.g. 50 Mbps):

```bash
iperf3 -c {HostIpAddress} -t 60 -u -R -b 50M
```

Watch the output on the client for packet loss and jitter values. Both should be
(very) low. Ideally, packet loss remains less than 5% and jitter below 1 ms.

For Android clients use
[PingMaster](https://play.google.com/store/apps/details?id=com.appplanex.pingmasternetworktools).

For iOS clients use [HE.NET Network Tools](https://apps.apple.com/us/app/he-net-network-tools/id858241710).

If you are testing a remote connection (over the internet), you will need to
forward the port 5201 (TCP and UDP) from your host.

### Packet loss (Buffer overrun)
If the host PC (running Prism) has a much faster connection to the network
than the slowest segment of the network path to the client device (running
Moonlight), massive packet loss can occur: Prism emits its stream in bursts
every 16 ms (for 60 fps), but those bursts can't be passed on fast enough to the
client and must be buffered by one of the network devices inbetween. If the
bitrate is high enough, these buffers will overflow and data will be discarded.

This can easily happen if e.g., the host has a 2.5 Gbit/s connection and the
client only 1 Gbit/s or Wi-Fi. Similarly, a 1 Gbps host may be too fast for a
client having only a 100 Mbps interface.

As a workaround the transmission speed of the host NIC can be reduced: 1 Gbps
instead of 2.5 or 100 Mbps instead of 1 Gbps. A technically more advanced
solution would be to configure traffic shaping rules at the OS level, so that
only Prism's traffic is slowed down.

Such a solution on Linux could look like that:

```bash
# 1) Remove existing qdisc (pfifo_fast)
sudo tc qdisc del dev <NIC> root

# 2) Add HTB root qdisc with default class 1:1
sudo tc qdisc add dev <NIC> root handle 1: htb default 1

# 3) Create class 1:1 for full 10 Gbit/s (all other traffic)
sudo tc class add dev <NIC> parent 1: classid 1:1 htb \
    rate 10000mbit ceil 10000mbit burst 32k

# 4) Create class 1:10 for Prism game stream at 1 Gbit/s
sudo tc class add dev <NIC> parent 1: classid 1:10 htb \
    rate 1000mbit ceil 1000mbit burst 32k

# 5) Filter UDP source port 47998 into class 1:10
sudo tc filter add dev <NIC> protocol ip parent 1: prio 1 \
    u32 match ip protocol 17 0xff \
    match ip sport 47998 0xffff flowid 1:10
```

In that way only the Prism traffic is limited by 1 Gbit. This is not persistent on reboots.
If you use a different port for the game stream, you need to adjust the last command.

Prism versions > 0.23.1 include improved networking code that should
alleviate or even solve this issue (without reducing the NIC speed).

### Packet loss (MTU)
Although unlikely, some guests might work better with a lower
[MTU](https://en.wikipedia.org/wiki/Maximum_transmission_unit) from the host.
For example, an LG TV was found to have 30–60% packet loss when the host had MTU
set to 1500 and 1472, but 0% packet loss with a MTU of 1428 set in the network card
serving the stream (a Linux PC). It's unclear how that helped precisely, so it's a last
resort suggestion.

## Linux

### Capture fails after login with the monitor asleep

If KWin has no outputs when Prism starts, initial encoder probes can report that
no display or encoder is available. Wake or connect the monitor and retry the
stream. Prism retries capture discovery on later display queries and capture
requests until it finds a backend; restarting Prism is no longer required for
an empty startup probe. The configured capture method is still respected.

Steam can independently remain running without a usable window if its desktop
autostart encounters the same missing-display condition. Once the desktop is
visible, exit Steam and reopen it. Prism's capture recovery does not restart or
modify the normal desktop Steam client.

### Hardware Encoders throttle/drop FPS during high GPU load
Capture methods (`wlgrab`) or encoders (`nvenc`, `vaapi`) that utilize EGL contexts may exhibit FPS drops
in conjunction with a Prism installation that runs in a sandboxed or reduced permissions state
(Flatpak, AppImage, or when using Portal capture) due to the lack of active CAP_SYS_NICE process permissions
needed to set up high priority EGL contexts.

To check if you are affected by this issue, look out for this message in your Prism log:
```
Warning: EGL: context priority set to HIGH but CAP_SYS_NICE capability is missing
```

`install-source.sh` installs Prism under `~/.local` without setting file capabilities.
The RPM and Arch packages grant `CAP_SYS_NICE` to Prism. Run
`getcap ~/.local/bin/prism` to check a source install. An empty result means
the executable has no file capabilities.

For [headless HDR](headless-hdr.md), this warning describes Prism's EGL context.
The private `prism-labwc` compositor requests its own high-priority Vulkan queue
and falls back to normal priority if the driver denies the request. Compositing
and color conversion still need GPU time even when NVENC utilization is low.
Try lowering the game's render resolution or graphics settings and compare the
received frame rate and host processing time. The recommendations below apply
to regular desktop sessions.

> [!IMPORTANT]
> Switching to Vulkan encoding should resolve the issue for the majority of configurations, but refer to this
> table for recommended configurations (especially if Vulkan encoding is not supported on your system):
> | Desktop Environment | Vulkan Supported? | Recommended Prism Install Type | Recommended Capture & Encoder Configuration       |
> |:--------------------|-------------------|-----------------------------------|--------------------------------------------------:|
> | KDE Plasma          | Yes               | Any                               | `portal` or `kwin` capture with `vulkan` encoding |
> | KDE Plasma          | No                | Non-Sandboxed                     | `kwin` capture with `vaapi`/`nvenc` encoding      |
> | GNOME / other       | Yes               | Any                               | `portal` capture with `vulkan` encoding           |
> | GNOME / other       | No                | Non-Sandboxed                     | `kms` capture with `vaapi`/`nvenc` encoding       |

### Hardware Encoding fails
Due to legal concerns, Mesa has disabled hardware decoding and encoding by default.

```txt
Error: Could not open codec [h264_vaapi]: Function not implemented
```

If you see the above error in the Prism logs, compiling *Mesa* manually may be required. See the official Mesa3D
[Compiling and Installing](https://docs.mesa3d.org/install.html) documentation for instructions.

> [!IMPORTANT]
> You must re-enable the disabled encoders. You can do so by passing the following argument to the build
> system. You may also want to enable decoders, however, that is not required for Prism and is not covered here.
> ```bash
> -Dvideo-codecs=h264enc,h265enc
> ```

> [!NOTE]
> Other build options are listed in the
> [meson options](https://gitlab.freedesktop.org/mesa/mesa/-/blob/main/meson_options.txt) file.

### Portal token issues
Portal capture requires you to manually approve Remote Desktop permissions via an on-screen prompt on the host.
This creates a portal token which is used to automaticaly reauthorize on subsequent reconnects, but under certain
circumstances (a Prism crash, switching to another desktop environment, or if a monitor hotplug event occurs)
the portal token may become lost or invalid, necessitating manual re-approval of capture permissions.

Users of the KDE Plasma desktop can bypass this issue either by switching to `kwin` capture or setting the following
configuration to enable permanent capture autorization for Prism via Portal capture:
```
flatpak permission-set kde-authorized remote-desktop dev.lizardbyte.app.Prism yes
```
> [!NOTE]
> Although this configuration is plumbed through Flatpak, it will work with any supported Prism installation type.

### Input not working
After installation, the `udev` rules need to be reloaded. Our post-install script tries to do this for you
automatically, but if it fails, you may need to restart your system.

If the input is still not working, you may need to add your user to the `input` group.

```bash
sudo usermod -aG input $USER
```

#### Multiseat

If you run multiple concurrent Wayland sessions on separate logind seats (e.g. `seat0`, `seat1`),
your compositor may ignore injected input unless Prism's virtual devices are assigned to the correct seat.

Prism determines its target seat from `XDG_SEAT`, which is typically set automatically by your display manager.
If needed, you can override it manually in your systemd service file or shell environment before starting Prism.

When the seat is not `seat0`, Prism appends the seat name to its virtual device names, for example:

- Keyboard passthrough (seat1)
- Prism PS5 (virtual) pad (seat1)

Prism creates two mouse devices: a relative one and an absolute one.

To assign Prism's virtual devices to the correct seat, create this udev rules file
(/etc/udev/rules.d/72-prism-virtual-seat.rules):
```udev
SUBSYSTEM=="input", KERNEL=="input*", ATTR{name}=="*(seat1)*", TAG+="seat", ENV{ID_SEAT}="seat1"
```

Then reload udev:

```bash
sudo udevadm control --reload-rules && sudo udevadm trigger -s input
```

### Headless session does not start

Headless capture is desktop-environment independent, but requires an accessible systemd
user manager, labwc with its wlroots headless backend, `wlr-randr`, Xwayland, PipeWire,
and `pactl`. Steam headless mode additionally requires bubblewrap (`bwrap`) for
controller-device isolation.
Mirror capture and any otherwise-supported virtual-display mode remain available
when that ownership backend is missing.

Inspect the private labwc session with:

```bash
systemctl --user status prism-headless-session.service \
  prism-input-bridge.service prism-headless-steam.service
systemctl --user show prism-headless-session.service \
  prism-input-bridge.service prism-headless-steam.service \
  -p ActiveState -p ControlGroup
cat "$XDG_RUNTIME_DIR/prism-headless.state"
tail -n 200 ~/.local/state/prism-headless.log
```

Labwc is the session's only compositor and runs directly on `WLR_BACKENDS=headless`;
Prism does not inherit the desktop's `WAYLAND_DISPLAY` or `DISPLAY`. One ten-second
wall-clock deadline starts with the labwc service and covers its owned Wayland and
Xwayland sockets, the `HEADLESS-1` output, the exact client mode, the wlroots
screencopy/DMA-BUF/output and virtual-input protocols, and the input bridge's matching
ready marker. Socket creation alone is not readiness. Steam sessions get a separate
ten-second process check after compositor readiness.

The video path uses wlroots screencopy on only the verified private socket and output.
Prism requests compositor-provided DMA-BUF frames for its existing VAAPI/CUDA encoding
paths, with the existing system-memory path available when required by the selected
encoder. Keyboard and mouse events enter labwc through wlroots virtual pointer and
keyboard protocols; controllers remain direct Prism uinput devices. Xwayland remains
necessary because Steam, Proton, and many games are X11 clients even though native
Wayland applications use the private socket directly. Audio continues through the
isolated `prism-headless` sink.

Prism atomically publishes version 4 state and a `wlroots:<session>` capture override
only after every compositor, mode, input, and audio phase succeeds. The state binds that
session to one `wayland-<n>` socket, `HEADLESS-1`, Xwayland display, and client mode. A
malformed, stale, or unavailable override is a hard capture failure and never selects the
desktop, portal, mirror, virtual display, or another compositor.

The phase-specific errors distinguish the failure:

- `labwc exited before headless readiness` means the owned compositor terminated.
- `labwc did not publish an owned Wayland socket within 10s` or
  `labwc did not publish an owned Xwayland socket within 10s` means the corresponding
  socket did not appear in the compositor's cgroup.
- `labwc did not expose HEADLESS-1 within 10s` means the headless backend did not create
  the expected output.
- `labwc did not apply <width>x<height>@<fps> within 10s` means the exact custom mode
  could not be applied.
- `labwc is missing required output, DMA-BUF, screencopy, or virtual-input protocols`
  means the installed compositor cannot support Prism's direct capture/input contract.
- `Prism input bridge did not become ready within 10s` means the bridge could not create
  its virtual pointer and keyboard on the owned socket.
- `Steam did not start within 10s after labwc readiness` means compositor, capture, and
  input phases passed but the session-owned Steam process did not appear.

Any of these errors rolls back the attempt. Prism does not retry labwc automatically
and does not silently switch to mirror or virtual-display capture.

Rollback and normal teardown remove the capture override first so the input bridge
releases its evdev grabs, then stop the app scope, Steam unit, input bridge, and labwc in
that order. They unload only recorded audio modules and restore only the recorded
physical default sink. An upgrade removes Prism's obsolete persistent labwc unit and
persistent input-bridge enablement without removing user-created labwc configuration.
Version-two and version-three state is accepted only by one-time migration cleanup; an
active session reader accepts only version four.

After a Steam headless stream, `prism-steam-restore.service` waits five seconds before
returning Steam to the desktop. Starting another headless Steam stream during that grace
period cancels the restore and avoids a shutdown/relaunch cycle. If the desktop has no
active output (for example, while the monitor is off), restoration waits until an output
returns. This prevents Steam from starting without a display and remaining stuck in the
background. The check uses `xrandr` against the desktop X server, including Xwayland on
a Wayland desktop. A new headless session cancels this wait as well.

Inspect restoration with `journalctl --user -u prism-steam-restore.service`. A
"Waiting for a desktop output" message means Steam will start once the desktop output
becomes available.

Synchronized games start Steam with `-silent` and the exact `steam://rungameid/<appid>`
URL on its initial command line. This keeps Steam's window and Gamepad UI hidden while
the game starts. The separate Steam Headless entry still launches the full Steam UI.

Private labwc headless sessions are SDR. Native multi-touch/pen injection is not part of
this path; client touch emulated as an absolute mouse remains supported.

### Virtual display does not start

Virtual-display capture asks `krfb-virtualmonitor` for `Virtual-Prism-Virtual` and
explicitly associates the process with KDE's trusted `org.kde.krfb.virtualmonitor`
desktop entry. Prism gives the output one ten-second wall-clock deadline; each
`kscreen-doctor` probe is independently limited to one second.

Inspect the virtual lifecycle log with:

```bash
tail -n 200 ~/.local/state/prism-virtual.log
kscreen-doctor -o
```

The startup error identifies whether Krfb exited, remained active without publishing the
output, or KScreen repeatedly failed to return a valid configuration. A failed or
interrupted launch removes its capture override, audio routes, and exact Krfb process, and
restores only the physical outputs recorded as enabled before the attempt. Virtual mode
does not fall back to mirror or headless capture, so a failure cannot silently stream a
different display.

### Audio is loud, clipped, or distorted in virtual/headless mode

Each active capture mode must have exactly one `module-loopback` feeding the reserved
`prism-stream` sink. Idle Prism should have zero such loopbacks. Multiple identical routes
sum the same signal and cause amplification and clipping; Prism does not compensate with a
volume reduction or format conversion.

Inspect the current routes with:

```bash
pactl list short modules | grep 'module-loopback' | grep 'sink=prism-stream'
```

Stop the user service and run the idempotent reconciler if duplicates remain:

```bash
systemctl --user stop prism.service
~/.local/bin/prism-session-cleanup.sh
```

Expected counts are zero while idle and after teardown, and exactly one during a mirror,
portal, virtual, or headless stream.

### Prism delays restart after a crash

Prism intentionally reconciles per-stream resources before opening any listener. If a
confirmed headless process/scope, virtual monitor/output, session sink, loopback, recorded
physical output, or supported Prism virtual gamepad remains, startup fails closed and
`Restart=on-failure` retries. This can briefly delay restart while KWin re-enables only the
physical outputs recorded as disabled by Prism.

Inspect recovery status and logs with:

```bash
systemctl --user status prism.service
journalctl --user -u prism.service -b
tail -n 200 ~/.local/state/prism-recovery.log
cat "$XDG_RUNTIME_DIR/prism-virtual-desktop.state"
```

Do not delete a retained virtual-desktop state file unless you have manually restored every
output listed in it; that file is the evidence used for the next safe retry.

Prism's uinput and UHID gamepads are owned by the creating process's open kernel file
descriptors. When that process exits or crashes, the kernel destroys those devices.
Recovery waits for udev to settle and checks only Prism's exact supported virtual-gamepad
name prefixes. It never deletes arbitrary `/dev/input` or `/dev/hidraw` nodes; a remaining
confirmed Prism device blocks a second server instance until the kernel/udev teardown
finishes.

### KMS Streaming fails
KMS screencasting requires elevated privileges which are not allowed for Flatpak or AppImage packages.
This means that you must install Prism using the native package format of your distribution, if available.
KMS capture will soon be phased out in favour of XDG Portal Capture (which works with all package types).

### KMS Streaming; some windows flicker/disappear on KDE Plasma 6.5+
KWin's overlay support interferes with KMS capture. As of KWin 6.5 this is not yet set by default, but
for future versions that enables this by default, you may be able to disable again via a special
[environment variable](https://invent.kde.org/plasma/kwin/-/wikis/Environment-Variables#kwin_use_overlays):

```bash
export KWIN_USE_OVERLAYS=0
```

> [!NOTE]
> Disabling overlays will reduce KWin's rendering efficiency. Consider using XDG Portal Capture instead.

### KMS streaming fails on Nvidia GPUs
If KMS screen capture results in a black screen being streamed, you may need to
set the parameter `modeset=1` for Nvidia's kernel module. This can be done by
adding the following directive to the kernel command line:

```bash
nvidia_drm.modeset=1
```

Consult your distribution's documentation for details on how to do this. (Most
often grub is used to load the kernel and set its command line.)

### AMD encoding latency issues
If you notice unexpectedly high encoding latencies (e.g., in Moonlight's
performance overlay) or strong fluctuations thereof, your system's Mesa
libraries are outdated (<24.2). This is particularly problematic at higher
resolutions (4K).

Starting with Mesa-24.2, applications can request a
[low-latency mode](https://gitlab.freedesktop.org/mesa/mesa/-/merge_requests/30039)
by running them with a special
[environment variable](https://docs.mesa3d.org/envvars.html#envvar-AMD_DEBUG):
```bash
export AMD_DEBUG=lowlatencyenc
```
Prism sets this variable automatically, no manual
configuration is needed.

To check whether low-latency mode is being used, one can watch the VCLK and DCLK
frequencies in amdgpu_top. Without this encoder tuning both clock frequencies
will fluctuate strongly, whereas with active low-latency encoding they will stay
high as long as the encoder is used.

<div class="section_buttons">

| Previous      |                    Next |
|:--------------|------------------------:|
| [API](api.md) | [Building](building.md) |

</div>

<details style="display: none;">
  <summary></summary>
  [TOC]
</details>
