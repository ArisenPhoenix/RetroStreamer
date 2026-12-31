# controllers

Help for Bluetooth controllers on the Linux computers people play on. ArchStreamer does not
need any of it.

## Controller Names

`controller_names.py` is a small GTK window that adds controllers, shows which ones are on and
their battery, and gives them names. Only controllers are listed. It searches just long enough
to find one, because a computer that is searching can miss a controller that reconnects.

```bash
python3 deploy/controllers/install_controller_names.py
```

That puts it in this account's app menu. `sudo` and `--system` do it for every account. The
launcher starts the file in this checkout. It needs GTK 4 and libadwaita 1.5, which Ubuntu
24.04 and later have.

## btusb: controllers refused when they reconnect

A paired PS4 controller connects after its PS button and is hung up on about 4 seconds later.
The controller asks for its first channel right after the link is encrypted. That request and
the "encrypted" event reach the computer over different USB endpoints, and when the request
comes first the kernel refuses it. A recording made with `btmon` shows `Connection refused -
security block` just before `Encryption Change`.

`btusb/hold-unencrypted-data.patch` lets such a request wait for the event. It was seen and
fixed on a MediaTek MT7922 (18 to 24 ms late) and an Intel AX210 (58 ms late), with Ubuntu's
7.0.0 kernels. The longest wait is the module parameter `unencrypted_hold_ms`.

```bash
deploy/controllers/btusb/build.sh
```

```bash
sudo deploy/controllers/btusb/try.sh
```

```bash
sudo deploy/controllers/btusb/install.sh
```

`try.sh` lasts until the next restart, and `try.sh off` ends it sooner. `install.sh` keeps the
driver, and `install.sh remove` takes it out. Both work for one kernel only: after a kernel
update Ubuntu's own driver is used again, so build and install once more. With Secure Boot on,
the kernel refuses this driver, because it is not signed.

The patch changes a Linux kernel file and is under that file's license, GPL-2.0-or-later.
