# LG webOS 8BitDo driver

Makes 8BitDo controllers work through their 2.4 GHz USB adapter on a **rooted** LG webOS TV.
Written for a 55QNED85A6C.

> **Status:** in use on a 55QNED85A6C (webOS 25) with an 8BitDo Ultimate 2 Wireless, in X-input and D-input mode.
> Turning the TV on with the controller works there soon after the TV was turned off. After a
> whole night in standby it did not; 1.16.1 may fix that.
> Other TVs, other controllers and several players at once are only tested with emulated adapters.

It is one small static program: no Python, libraries or kernel modules needed on the TV. Apps see
each controller as an Xbox Series X|S controller, or another type you choose. Up to four adapters work at once.

![The settings app](docs/app.png)

## What you need

- An LG webOS TV **rooted** with [Homebrew Channel](https://github.com/webosbrew/webos-homebrew-channel), whose root
  status has to be OK. See [Which TVs](#which-tvs).
- An 8BitDo controller with its 2.4 GHz USB adapter.

## Install with the app

1. **Uninstall any other 8BitDo driver or bridge** from the TV and reboot it. Two drivers fight over the adapter.
2. Plug the adapter into the TV.
3. Install **8BitDo Driver** on the TV, for example with [webOS Dev Manager](https://github.com/webosbrew/dev-manager-desktop):
   **[Download version 1.18.0](https://github.com/nickcst/LG-WebOS-8bitdo-Driver/raw/main/dist/8bitdo-driver-1.18.0.ipk)** (.ipk)
4. Open it and choose **Install driver**. Until then, use the TV's own remote.
5. Set the controller to **2.4G** (not Bluetooth) and turn it on.

The driver is inside the app, starts on every boot and keeps running when the app is closed. After an update of the app, open it
once and accept the driver's update. On webOS 26 the app can not install the driver; use a computer.

## Install from a computer

You also need the TV's IP address (in the TV's network settings), Homebrew Channel's SSH server turned on, its root password,
and a computer on the same network. On Windows, install [Git for Windows](https://git-scm.com/download/win)
and run the commands in **Git Bash**. On macOS and Linux, use the normal terminal.

1. **Uninstall any other 8BitDo driver or bridge** from the TV and reboot it. Two drivers fight over the adapter.
2. Plug the adapter into the TV.
3. On the computer, run this with your TV's IP address instead of `<tv-ip>`:

   ```sh
   git clone https://github.com/nickcst/LG-WebOS-8bitdo-Driver
   cd LG-WebOS-8bitdo-Driver
   sh install.sh root@<tv-ip>
   ```

   Type `yes` if asked about the host's authenticity, then the TV's root password. Nothing appears
   while you type the password.
4. Set the controller to **2.4G** (not Bluetooth), in X-input mode if it has a mode switch, and turn it
   on. The D-pad should now move the focus on the TV's Home screen.

The driver starts right away and on every boot. The installer ends with a report of what the TV sees.
`IDLE` in that report only means that the controller was not on yet.

**Update:** run `git pull`, then the install command again. Your options are kept.
**Uninstall:** run `sh uninstall.sh root@<tv-ip>`.

An LG firmware update can remove root, and the driver with it.

## Settings app

The app sets which controller apps see, what every button does, and the options below. It also
installs, updates and removes the driver. To install the app from a computer, run this in the project folder:

```sh
sh install-app.sh root@<tv-ip>
```

It needs webOS 25 or older: webOS 26 does not let apps use
Homebrew Channel's root access. To remove the app, delete it like any other; the driver stays until
you choose "Remove driver" in the app or run `uninstall.sh`.

**Test controller** shows every button, trigger and stick as apps get them, and lets the controller rumble.

![The controller test](docs/test.png)

**Nintendo Switch type:** the browser that runs many TV apps does not see emulated Nintendo controllers, so pick an Xbox
or PlayStation type if an app does not react. In this app, the controller acts as the TV remote instead.

**Controller mode** leads you step by step from X-input to D-input mode or back, and **Turn the controller off** shows
how to do that. While these are open, the TV stays on even if the controller normally turns it off.

**L4, R4 and paddles:** in the button layout, choose the button and press it when asked. In
X-input mode the controller usually turns these into standard buttons itself, so the TV cannot tell
them apart. They are separate in D-input mode: turn the controller off, then hold B while turning it on
(on models that support this with the 2.4 GHz adapter; it may need current 8BitDo firmware, and some
controllers go back to X-input the next time they are turned on).

**On-screen keyboard:** LG's keyboard ignores controllers. While it is open, the driver turns the D-pad or
left stick, A and B into the remote's arrows, OK and Back. If that does not happen in some app, assign
"TV remote on/off" to a button in the layout and switch by hand. A keyboard that reads controllers itself, such as TV Keyboard,
gets the whole controller while it is open, in every app. For developers: it stays connected to the Unix socket
`/tmp/8bitdo-driver.keyboard` for that time.

**Apps that ignore controllers:** when an app opens, the driver looks through its files on the TV. If it can read them
and finds no support for controllers, the D-pad or left stick, A and B act as the TV remote. Apps that load from the internet
cannot be judged that way and keep the controller. If an app gets it wrong, change it under "Remote control in apps".

### Which TVs

The TV has to be rooted, with Homebrew Channel. That is not possible on every model and firmware.

| webOS | Year | |
|---|---|---|
| 25 | 2025 | Confirmed on a TV (55QNED85A6C) |
| 6, 22, 23, 24 | 2021–2024 | Should work, not tried on a TV |
| 3, 4, 5 | 2016–2020 | Should work from 1.15.0 on. Tested with Linux 4.4 and with the app in Chromium 38 and 53, not on a TV |
| 1, 2 | 2014–2015 | Unknown |
| 26 | 2026 | The app is blocked; the driver can be tried from a computer |

Turning the TV on and off, Home and the on-screen keyboard rely on services of the TV that can differ between versions.
If one of them does nothing on yours, the controller itself still works.

## Options

Without the app, options go after `--`, for example `sh install.sh root@<tv-ip> -- --guide home`.
They replace all options set before. Without `--`, an update keeps the current ones; a bare `--` resets them.

| Option | Effect |
|---|---|
| `--pad TYPE` | Controller that apps see: `series` (default), `360`, `dualsense`, `ds4` or `switch` |
| `--guide ACTION` | Short press of the Guide (Xbox) button: `pass` leaves it to the TV (default), `home` opens the Home screen, including one picked in [Home Chooser](https://github.com/webosbrew/home-chooser), `app:ID` opens an app, `button:NAME` acts as another button, `off` does nothing |
| `--guide-hold ACTION` | The same for a long press (0.4 seconds or more). The default, `pass`, sends it to the app in use, for example to open a streaming app's menu. |
| `--map FROM:TO` | Make a button act as another one; repeatable. Buttons: `a b x y lb rb lt rt back start guide l3 r3 up down left right`; `TO` can also be `none`, `remote` to switch between controller and TV remote, or `volup`, `voldown` or `mute` for the TV's volume. For an extra button, `FROM` is the name the log shows when it is pressed, such as `x14.0`, `k132` or `r10.0`. |
| `--swap-ab` | Swap A with B and X with Y |
| `--deadzone N` | Ignore the inner N percent of the sticks (0 to 50) |
| `--rumble N` | Rumble strength in percent; 0 turns it off |
| `--power-on` | Turning a controller on turns the TV on. Only possible while the TV's standby keeps the driver running and the USB port powered |
| `--usb-wake` | The same, and let the adapter wake a TV that is fully asleep, if its USB port has power then. Only while no controller is connected, so that one going to sleep does not turn the TV on |
| `--power-off` | Turning the controller off by holding Home turns the TV off. A controller that turns itself off does not, and neither does holding B together with Home |
| `--no-keyboard` | Do not act as the TV remote while the on-screen keyboard is open |
| `--no-home-remote` | Do not act as the TV remote on the Home screen, LG's or the one you chose instead |
| `--no-remote-auto` | Do not act as the TV remote in apps whose files show no support for controllers |
| `--remote-app ID` | Act as the TV remote in this app, too; repeatable |
| `--remote-all`, `--pad-app ID` | Act as the TV remote in every app, except in these |
| `--no-dinput` | Leave adapters in D-input mode alone |
| `--id VID:PID` | Also handle this USB device (hex) |
| `--all` | Handle Xbox 360-type pads of every vendor |
| `-v` | Log every input report |

## If it does not work

Run this with the controller on, and include the output in a bug report:

```sh
ssh root@<tv-ip> 'cd /var/lib/webosbrew/8bitdo || cd /media/developer/8bitdo || cd /home/root/8bitdo
  ./8bitdo-driver probe; cat /tmp/8bitdo-driver.log'
```

| What you see | Meaning |
|---|---|
| `no 8BitDo adapter found on USB` | The TV does not see it: try another USB port, without a hub. If it is listed as "ignored", reinstall with `--id` and its ID. |
| `IDLE: no controller connected` | The adapter works, but the controller is off, not paired, or in Bluetooth mode. |
| `unsupported mode` | Switch the controller to X-input (often: hold X while turning it on). |
| `uinput` is not `ok` | The TV cannot create virtual controllers, or you are not root. |
| Log says `no input yet` | The adapter was woken up but the controller sends nothing. |
| Log says `controller is sending input` | The driver works. If one app still ignores the controller, restart that app. |

## How it works

In X-input mode the adapter looks like a wired Xbox 360 controller but sends nothing until it gets
the Xbox 360 "set LED" packet. LG's kernel never sends it: `xpad` either lacks the adapter's USB ID or
is built without LED support. This driver takes the adapter over through usbfs, sends the packet,
and republishes the input through uinput. It recognises adapters by vendor and interface type and
reads endpoints from the descriptors, so it is not tied to one model.

In D-input mode the kernel already decodes the input but with a layout apps do not expect, so the
driver grabs that device and remaps it. The original stays visible, though silent. Rumble
works in X-input mode, and in D-input mode only on the Ultimate 2 and Ultimate 3C+ with firmware that supports it.

Not supported: Switch mode, and 8BitDo's Xbox-licensed models, which use a different protocol.

## Development

```sh
pip install ziglang
make          # builds bin/ for 32- and 64-bit ARM
make test     # needs qemu-system-aarch64, zstd, cpio, kmod, dpkg, curl
make ipk      # builds the .ipk in dist/, needs Node.js
make test-app # needs Node.js with playwright
```

`make test` boots a VM for each binary and checks the driver against emulated USB adapters, then
the installer. `make test-app` drives the settings app in Chromium with remote-control keys.

The wake-up behaviour was first documented by
[webos-ultimate2c-bridge](https://github.com/rohankmr414/webos-ultimate2c-bridge). No code is shared.

## License and disclaimer

[MIT](LICENSE). Use at your own risk. This project is not affiliated with LG or 8BitDo.
