# LG webOS 8BitDo driver

Makes 8BitDo controllers work through their 2.4 GHz USB adapter on a **rooted** LG webOS TV.
Written for a 55QNED85A6C.

> **Status:** version 1.3.0 is confirmed working on a 55QNED85A6C with an 8BitDo adapter that shows up as `2dc8:301c`
> while idle. Other adapters, rumble and several players are only tested with emulated adapters in a VM.

It is one small static program: no Python, libraries or kernel modules needed on the TV. Apps see
each controller as an Xbox Series X|S controller. Up to four adapters work at once.

## What you need

- An LG webOS TV **rooted** with
  [Homebrew Channel](https://github.com/webosbrew/webos-homebrew-channel), with its SSH server turned on.
- The TV's IP address (in the TV's network settings) and its root SSH password.
- An 8BitDo controller with its 2.4 GHz USB adapter.
- A computer on the same network. On Windows, install [Git for Windows](https://git-scm.com/download/win)
  and run the commands in **Git Bash**. On macOS and Linux, use the normal terminal.

## Install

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

**Update:** run `git pull`, then the install command again.
**Uninstall:** run `sh uninstall.sh root@<tv-ip>`.

An LG firmware update can remove root, and the driver with it.

Options go after `--`, for example `sh install.sh root@<tv-ip> -- --no-rumble`:

| Option | Effect |
|---|---|
| `--home-button` | A short press of the Xbox button opens the TV's Home screen instead of the Xbox app, including one picked in [Home Chooser](https://github.com/webosbrew/home-chooser) on webOS 25. Holding it still reaches apps, for example to open a streaming app's menu; they no longer see short presses. |
| `--x360` | Appear as an Xbox 360 controller instead; try this if an app does not recognise the pad |
| `--no-rumble` | Do not offer rumble to apps |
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
driver grabs that device and remaps it. The original stays visible, though silent, and rumble is not
available, so X-input mode is the better choice.

Not supported: Switch mode, and 8BitDo's Xbox-licensed models, which use a different protocol.

## Development

```sh
pip install ziglang
make          # builds bin/ for 32- and 64-bit ARM
make test     # needs qemu-system-aarch64, zstd, cpio, kmod, dpkg, curl
```

`make test` boots a VM for each binary and checks the driver against emulated USB adapters, then
the installer.

The wake-up behaviour was first documented by
[webos-ultimate2c-bridge](https://github.com/rohankmr414/webos-ultimate2c-bridge). No code is shared.

## License and disclaimer

[MIT](LICENSE). Use at your own risk. This project is not affiliated with LG or 8BitDo.
