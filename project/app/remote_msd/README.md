# msd_http - remote media as USB CD-ROM or disk

`msd_http` makes an image served over HTTP/HTTPS or stored as a local file
appear on the PC as a read-only USB CD-ROM or USB disk.
It is built for Luckfox Pico Pro Max (RV1106, Buildroot Linux).

`msd_http` runs a tiny web control server (port 8080) with a JavaScript page
for saved image URLs. Saved configuration is loaded from `/userdata`. The
page writes changes only when you press **Save configuration**; mounting does
not save configuration. Runtime files go to tmpfs.

## How it works

```
browser --> control web server (port 8080) --> msd_http session
HTTP(S) server <-- Range GETs -- msd_http <-- /dev/nbd0 -- usb gadget --USB--> PC
```

1. The control server accepts a URL from the web page (`POST /mount`).
2. `msd_http` asks the URL for the media size (`HEAD`, or `Range: bytes=0-0`).
   For `https://` URLs, it checks the server certificate and host name with
   the CA bundle at `/etc/ssl/cert.pem`. Set `SSL_CERT_FILE` to use another
   CA file. For `file://` URLs, it opens the local file and reads its size
   with `stat`.
3. It serves the URL as a read-only NBD device (`/dev/nbd0`). NBD reads are
   turned into HTTP Range requests. A small block cache (default 64 KB blocks,
   4 MB total) hides HTTP latency from the USB host. `file://` reads use
   `pread()` on the board and do not use the network or cache.
4. It configures the USB mass storage gadget in configfs with
   `lun.0/file=/dev/nbd0`, `ro=1`, and `cdrom=1` (CD-ROM) or `cdrom=0`
   (disk). Then it binds the gadget to the UDC. The host shows the device
   name as `DiskEmu` / `Net CD-ROM` (or `Net USB Disk`) / `0100`. These are
   the USB strings and the SCSI inquiry string (`lun.0/inquiry_string`).
5. The RJ45 port is brought up on `eth0` by `/etc/init.d/S40network`. DHCP
   is the default. A static IPv4 address can be saved in
   `/userdata/network.conf` with `netconfig` (see "Network configuration and
   time sync").

Kernel options used in `luckfox_rv1106_linux_defconfig`:
`CONFIG_BLK_DEV_NBD=y`, `CONFIG_USB_CONFIGFS=y`,
`CONFIG_USB_CONFIGFS_MASS_STORAGE=y`, `CONFIG_CONFIGFS_FS` (selected by
`USB_LIBCOMPOSITE`). RNDIS is disabled.

## Control web server

At boot, the init script `/etc/init.d/S99msdhttp` starts `msd_http web` on
port 8080.

Open `http://<device-ip>:8080/` in a browser:

- The mount mode belongs to each image. The **Mode** column shows the mode
  for each image.
- The URL table has columns for selection, **Name**, **Mode**, URL, and
  **Edit** / **Delete**.
- Enter a name, image URL, and **Mode**, then press **Add URL**. The mode
  options are **Auto (from file type)**, **CD-ROM**, and **USB disk**. Auto
  uses the URL file extension: `.iso` and `.udf` use **CD-ROM**; all other
  files use **USB disk**. The selected mode is stored in the configuration.
- URLs can use `http://`, `https://`, or `file://`. A `file://` URL points to
  a file on the board, for example `file:///mnt/sdcard/image.iso` (the SD card
  auto-mount) or `file:///userdata/image.iso`. It is not a file on the PC
  browser.
- Press **Edit** on a row to change the name, mode, or URL of that entry.
  Press **Apply edit** to update the page list, then **Save configuration**
  to write it to `/userdata/etc/msd_http.cfg`.
- Select one row and press **Mount selected URL**. The mount uses the mode
  recorded for that image. If media is already mounted, it is replaced.
- Press **Save configuration** to write the URL list, modes, and `last_used`
  to `/userdata/etc/msd_http.cfg`.
- Press **Unmount** to remove the media from the PC.

The page loads `/app.js` from the board. The script reads JSON from
`/api/config` and updates the table.

HTTP endpoints (also usable with `curl`):

| Method   | Path             | Action                                              |
|----------|------------------|-----------------------------------------------------|
| GET      | `/`              | HTML control page                                   |
| GET      | `/app.js`        | JavaScript for the control page                     |
| GET      | `/api/config`    | JSON saved configuration (`urls` and `last_used`)   |
| POST     | `/api/config`    | validate and save JSON configuration to `/userdata/etc/msd_http.cfg` |
| GET      | `/status`        | JSON status (`idle`, or `mounted` with mode, URL, and size) |
| POST     | `/mount`         | body `url=<urlencoded image url>`; optional `mode=cdrom` or `mode=disk` override |
| GET      | `/mount?url=...` | same as POST (URL-encoded)                          |
| POST/GET | `/stop`          | unmount and teardown the USB gadget                 |

If `mode` is missing, the server uses the saved mode of the image entry.
If the URL is not saved, the server uses the same extension rule (`.iso`
and `.udf` are CD-ROM, other files are USB disk).

Examples:

```sh
curl http://192.168.0.10:8080/status
curl -X POST --data-urlencode "url=http://192.168.1.10/images/ubuntu.iso" \
     http://192.168.0.10:8080/mount
curl -X POST -d "mode=disk" \
     --data-urlencode "url=http://192.168.1.10/images/disk.img" \
     http://192.168.0.10:8080/mount
curl -X POST --data-urlencode "url=file:///mnt/sdcard/image.iso" \
     http://192.168.0.10:8080/mount
curl -X POST http://192.168.0.10:8080/stop
curl http://192.168.0.10:8080/api/config
curl -X POST -H "Content-Type: application/json" \
     --data '{"urls":[{"name":"Ubuntu ISO","url":"http://192.168.1.10/images/ubuntu.iso","mode":"cdrom"}],"last_used":"http://192.168.1.10/images/ubuntu.iso"}' \
     http://192.168.0.10:8080/api/config
```

On the board:

```sh
/etc/init.d/S99msdhttp start    # start control server (also runs at boot)
/etc/init.d/S99msdhttp stop
/etc/init.d/S99msdhttp status
```

Logs go to `/run/msd_http.log`. If opening a media URL fails, the web
error and the log show the cause. For HTTPS, `certificate is not yet
valid` or `certificate has expired` means the board clock is wrong. Check
`date`, sync with `/etc/init.d/S49time-sync restart`, then try again.
`cannot load CA certificates` means `/etc/ssl/cert.pem` is missing or
unreadable.

### One-shot mode (no web server)

```sh
/usr/bin/msd_http serve http://192.168.1.10/images/ubuntu.iso
/usr/bin/msd_http serve file:///mnt/sdcard/ubuntu.iso
    [--dev /dev/nbd0] [--name msd] [--chunk-kb 64] [--cache-kb 4096]
    [--pidfile /var/run/msd_http.pid] [--logfile /run/msd_http.log]
    [--connect-timeout 30] [--disk] [-d]
```

Add `--disk` to expose the image as a read-only USB disk instead of a
CD-ROM. In web mode, each image entry sets its own mode.

## Writability and runtime files

The Buildroot rootfs is `ubi0:rootfs`, mounted read-only (`ro`). At boot the
init wrapper (`/sbin/init`, from `/usr/libexec/root-overlay-init`) bind-mounts
the read-only root, mounts a tmpfs upper layer at `/run/root-upper`, and
mounts an overlay on `/run/root-new` with `noatime`. It then uses `pivot_root`
to make the overlay the root filesystem and starts BusyBox init. The old
read-only root is hidden under `/run/root-old`; the `/run` tmpfs hides these
mount points. The upper layer is limited to 32 MB of RAM.

So all writes to `/` (including `/etc` and `/var`) go to tmpfs and are lost
on reboot. The UBIFS root is never written, which avoids flash wear. The
SDK-generated `/etc/init.d/S20linkmount` attaches the userdata MTD partition
(mtd5) and mounts it at `/userdata` as a writable UBIFS filesystem with
`noatime`, so reads do not update access times on flash.
`msd_http` writes only to kernel interfaces (`/sys/kernel/config`,
`/dev/nbd0`, `/dev/null`), the PID file, and the log file unless you press
**Save configuration**.

### Saved configuration

`msd_http web` loads the last valid configuration on startup. It does not
auto-mount. The page stages URL list edits locally and writes them only when
you press **Save configuration**. Mounting does not write flash. It updates
`last_used` in memory only; press **Save configuration** to persist it.

The configuration file is JSON:

```json
{
  "urls": [
    {"name": "Ubuntu ISO", "url": "http://192.168.1.10/images/ubuntu.iso", "mode": "cdrom"}
  ],
  "last_used": "http://192.168.1.10/images/ubuntu.iso"
}
```

`urls` is the list of selectable images. Each entry has a user-specified
`name`, an `http://`, `https://`, or `file://` URL, and a `mode` (`cdrom` or `disk`). The page writes
the mode you choose when you add or edit an entry. URL entries must be
unique. A configuration holds up to 128 entries. If `mode` is absent in a
stored config, the server sets it from the URL extension. `last_used` is
the URL selected by the page when it opens; it must match one entry.

The file is `/userdata/etc/msd_http.cfg`. It contains only the JSON above.
There is no header, CRC, sequence number, or padding. The file is limited
to 32748 bytes. On save:

1. The JSON is written to `/run/config.tmp` in tmpfs and synced with
   `fsync()`.
2. The JSON is copied once to `/userdata/etc/msd_http.cfg`, then synced with
   `fsync()`.
3. The `/userdata/etc` directory is synced with `fsync()`.
4. `/run/config.tmp` is removed.

The temporary file is not created on the userdata partition, so saving does
not cause extra flash writes for a temporary file. A rename from tmpfs to
UBIFS is not possible because they are different filesystems. If power
fails during the copy to `msd_http.cfg`, the configuration file can be
incomplete. The loader skips an invalid configuration file.

If `/userdata` is not mounted, `msd_http` still runs, but it cannot load or
save configuration.

Runtime files use tmpfs:

| Path | Use |
|------|-----|
| `/` | Overlay with the read-only UBIFS root as lower layer and a tmpfs upper layer. Root filesystem writes stay in RAM and are lost on reboot. |
| `/run` | tmpfs. Holds `msd_http.pid`, `msd_http.log`, `config.tmp` (during configuration save), `resolv.conf`, `network.conf`, `network-config.log`, `eth-mac.log`, `led-link.log`, `ssh-setup.log`, `time-sync.log`, `sd-automount.log`, and `sdcard-mount.dev`. It also hides the root-overlay mount points (`root-lower`, `root-upper`, `root-new`, `root-old`). `/var/run` links to `/run`. |
| `/tmp` | tmpfs, mode `1777`. |
| `/etc/resolv.conf` | Symlink to `../run/resolv.conf`. `udhcpc` and `S40network` (static mode) write DNS to `/run/resolv.conf`. |
| `/etc/network/interfaces` | Documents the default DHCP configuration. It is not used by `S40network` and is not changed by the static IP option. |
| `/run/network.conf` | Runtime network configuration (`MODE`, `ADDRESS`, `GATEWAY`, `DNS`), generated from `/userdata/network.conf` by `/usr/libexec/network-config`. |

`luckfox-buildroot-msd-post.sh` prepares the rootfs:

- Creates `/var/log`, `/var/empty`, `/var/spool/cron`, `/var/lock`, `/lib/modules`, `/tmp`, `/userdata`, `/mnt/sdcard`, `/run/root-{lower,upper,new,old}`, and `/etc/periodic/*`.
- Installs `/usr/libexec/root-overlay-init` as `/sbin/init` in place of the BusyBox init symlink.
- Links `/var/run` to `/run` and `/var/spool/cron/crontabs` to `/etc/crontabs`.
- Links `/etc/resolv.conf` to `/run/resolv.conf`.
- Links `/etc/ssl/cert.pem` to the CA bundle at `/etc/ssl/certs/ca-certificates.crt`.
- Moves the default SSH files to `/etc/ssh.default`, removes any host keys from it, and links `/etc/ssh` to `/userdata/etc/ssh`.
- Clears `/etc/modules`, because the drivers are built in.
- Removes `/etc/init.d/S21appinit` (no oem partition in this image) and `/etc/init.d/S49ntp` (`S49time-sync` handles NTP).
- Installs `/usr/bin/msd_http`.

### SSH configuration in userdata

`/etc/ssh` is a symlink to `/userdata/etc/ssh`. SSH configuration and host
keys are kept on the writable `/userdata` partition, so they persist across
firmware updates and each device can have its own host keys.

The default files (`moduli`, `ssh_config`, `sshd_config`, `ssh_config.d`,
`sshd_config.d`) are kept in `/etc/ssh.default`. `/etc/init.d/S50sshd` runs
`/usr/libexec/ssh-setup` after `/userdata` is mounted and before starting
`sshd`:

- If `/userdata/etc/ssh` is missing, it creates the directory. If the path is
  not a directory, it moves the path to `/userdata/etc/ssh.invalid`.
- It copies missing default files from `/etc/ssh.default`. Existing files
  are kept.
- It checks each host key (`rsa`, `ecdsa`, `ed25519`). Missing or invalid keys
  are generated with `ssh-keygen`; an invalid key is moved to
  `ssh_host_<type>_key.bad`.
- It checks `/userdata/etc/ssh/sshd_config` with `sshd -t`. If the file is
  invalid, it is moved to `sshd_config.bak` and the default config is
  restored.
- Messages go to `/run/ssh-setup.log`.

To reset SSH configuration and host keys, remove `/userdata/etc/ssh` and
reboot. The service creates the defaults and new host keys on the next boot.

### SD card auto-mount

The Pro Max device tree keeps SDMMC in removable mode, so the card detect
pin reports card insertion and removal. Buildroot uses BusyBox mdev:
`/etc/init.d/S10mdev` starts the mdev daemon and `/etc/mdev.conf` calls
`/usr/libexec/sd-automount` for `mmcblk*` add/remove events. The script
checks `/sys/block/<dev>/device/type` and ignores `MMC` and `SDIO` devices,
so only SD cards are mounted.

- On insertion, the first filesystem found (FAT32/vfat, exFAT, or ext2/3/4)
  is mounted read-only at `/mnt/sdcard`.
- A card inserted before boot is mounted during the mdev initial scan. A
  card inserted after boot triggers a hotplug event handled by mdev.
- On removal, the card is lazily unmounted and the next insertion mounts
  again.
- Mount messages go to `/run/sd-automount.log`.

`/etc/fstab` also has `/dev/mmcblk1p1 /mnt/sdcard auto noauto,ro 0 0` for
manual mounts. The SDMMC host is `mmc1`, so the card is `/dev/mmcblk1`.

Mount logs are lost on reboot. SSH host keys are not in the image; they are
generated on first boot in `/userdata/etc/ssh`. To make new SSH host keys,
remove `/userdata/etc/ssh/ssh_host_*` and reboot.

## Network configuration and time sync

### Boot order and userdata

`/sbin/init` mounts the tmpfs-backed root overlay and starts BusyBox init.
`/etc/fstab` then mounts `/run` and `/tmp` on tmpfs. Buildroot `/etc/init.d/S*`
scripts run in name order. `/etc/init.d/S10mdev` starts
device handling and `/etc/init.d/S20linkmount` (generated by the SDK)
attaches the userdata MTD partition and mounts it at `/userdata`.
`/etc/init.d/S40network` then calls `/usr/libexec/network-config` and
`/usr/libexec/eth-mac` and configures `eth0`.
`/etc/init.d/S45led` starts the LED link monitor.
`/etc/init.d/S49time-sync` starts after networking.
`/etc/init.d/S50sshd` runs `/usr/libexec/ssh-setup` before starting `sshd`.
`/etc/init.d/S90crond` starts `crond` from `/etc/crontabs/root`, and
`/etc/init.d/S99msdhttp` starts `msd_http` last. So `/userdata` is mounted
before network configuration, SSH, time sync, cron, and `msd_http`.

### DHCP and optional static IP

No static address is configured in the image. By default `eth0` uses DHCP
through BusyBox `udhcpc`. `/etc/network/interfaces` documents the default
and is not changed.

To optionally use a static IPv4 address, use `netconfig` on the board:

```sh
netconfig show
netconfig static <address/cidr> <gateway|-> [dns ...]
/etc/init.d/S40network restart    # or reboot; SSH may disconnect
netconfig dhcp                    # return to DHCP
```

For example only:

```sh
netconfig static 192.168.1.50/24 192.168.1.1 192.168.1.1 1.1.1.1
```

If DNS is omitted, `8.8.8.8 8.8.4.4` is used. Use `-` or `none` for no
gateway. `netconfig` writes `/userdata/network.conf` and runs
`/usr/libexec/network-config`.

On each `S40network` start, `/usr/libexec/network-config` reads
`/userdata/network.conf`. If it has valid `mode=static`, the script writes
`/run/network.conf` with the static address, gateway, and DNS, and
`S40network` applies them. If the file is absent, has `mode=dhcp`, or has
invalid static settings, the script writes `MODE=dhcp` and `S40network`
starts `udhcpc`. Status messages go to `/run/network-config.log`.

You can also edit `/userdata/network.conf` directly:

```sh
mode=static
address=192.168.1.50/24
gateway=192.168.1.1
dns="192.168.1.1 1.1.1.1"
```

After a manual edit, run `/usr/libexec/network-config` before
`/etc/init.d/S40network restart`, or reboot. Static DNS is written to
`/run/resolv.conf` by `S40network`. DHCP DNS is written by `udhcpc` using
`/usr/share/udhcpc/default.script`.

### Optional MAC address

If `/userdata/etc/etheraddr` exists, `/usr/libexec/eth-mac` sets the MAC
address of `eth0` to the address in the file. `S40network` runs it before
configuring `eth0`, so the custom MAC is used for DHCP and static mode.

- Put one MAC address in the file, for example
  `AA:BB:CC:DD:EE:FF` (case-insensitive; `-` separators are also accepted).
- Empty, unreadable, or invalid addresses are ignored. The current MAC is
  kept and a message is written to `/run/eth-mac.log`.
- If the file is absent, the hardware MAC is used.
- To change the MAC, edit or delete `/userdata/etc/etheraddr` and run
  `/etc/init.d/S40network restart` or reboot.

### Ethernet link LED

The work LED (`/sys/class/leds/work`) uses the kernel heartbeat trigger.
This trigger has an `invert` setting. `/etc/init.d/S45led` starts
`/usr/libexec/led-link`, which checks the `eth0` carrier state every second:

- Ethernet link up: `invert=1`, so the heartbeat LED is inverted.
- Ethernet link down: `invert=0`, so the LED uses the normal heartbeat.

The monitor logs link changes to `/run/led-link.log`
(`/etc/init.d/S45led status`).

### Automatic NTP time sync

`/etc/init.d/S49time-sync` starts `/usr/libexec/time-sync` after networking.
It waits for an IPv4 address on `eth0` and a nameserver in `/run/resolv.conf`,
then runs the NTP daemon from the Buildroot `ntp` package:
`/usr/sbin/ntpd -q -n -g -c /etc/ntp.conf` with a 15 second watchdog.
`-q` sets the time and exits, `-n` avoids forking, and `-g` allows a large
clock offset on first boot.

- If the clock is not yet set, it retries every 5 seconds.
- After a successful sync, it saves the time to the RTC with `hwclock -w`
  and waits 6 hours (21600 seconds).
- If a later sync fails, it returns to 5 second retries until it succeeds.

Logs go to `/run/time-sync.log` (`/etc/init.d/S49time-sync status`).
`/etc/init.d/S90crond` only starts `crond`; there is no NTP cron entry so
there is only one time sync process.

## Build

The board config is `BoardConfig-SPI_NAND-diskemu-RV1106_Luckfox_Pico_Pro_Max-IPC.mk`
(a new target; `BoardConfig-SPI_NAND-Alpine-RV1106_Luckfox_Pico_Pro_Max-IPC.mk`
is unchanged), with `LF_TARGET_ROOTFS=buildroot`,
`RK_BUILDROOT_DEFCONFIG=luckfox_pico_msd_defconfig`, and
`RK_KERNEL_DEFCONFIG=luckfox_rv1106_linux_defconfig`. Select it from the
lunch menu under Custom, or link `.BoardConfig.mk` to it.

```sh
./build.sh app       # builds project/app/remote_msd -> /usr/bin/msd_http (static)
./build.sh kernel    # rebuilds the kernel with luckfox_rv1106_linux_defconfig
./build.sh rootfs    # builds the Buildroot rootfs (needs network for downloads)
./build.sh firmware  # adds the overlay and installs msd_http into the rootfs
```

Flash the full `output/image/update.img`. It includes `env.img` with
`root=ubi0:rootfs rootfstype=ubifs ubi.mtd=4 ro`. If you flash only `boot.img`
and `rootfs.img`, also flash `output/image/env.img` (SPI NAND offset `0x0`,
size `256K`), or write `sys_bootargs` in the U-Boot console. The old Alpine
env has `root=/dev/ram0 rootdev=ubi0:rootfs`; the Buildroot kernel has no
initramfs, so that old env panics with `VFS: Unable to mount root fs on
unknown-block(1,0)`. The `ro` option makes the read-only root mount explicit;
the kernel also defaults to read-only.

### Update rootfs files without flashing

You can replace a file in the real read-only root (`ubi0:rootfs`) without
flashing `rootfs.img`. You do not need `/userdata` for this. Copy the new
files to `/tmp` (tmpfs), then mount `ubi0:rootfs` a second time with
read-only, remount it read-write, copy the files, and reboot:

```sh
mkdir -p /mnt/rootfs
mount -t ubifs -o ro ubi0:rootfs /mnt/rootfs
mount -o remount,rw /mnt/rootfs
cp /tmp/led-link /mnt/rootfs/usr/libexec/led-link
cp /tmp/S45led /mnt/rootfs/etc/init.d/S45led
chmod 755 /mnt/rootfs/usr/libexec/led-link /mnt/rootfs/etc/init.d/S45led
sync
mount -o remount,ro /mnt/rootfs
umount /mnt/rootfs
reboot
```

This writes to the flash root filesystem once, so it is not wear-free.
`/userdata`, the network settings, and the SSH keys are not changed.
Do not change files that are open while the overlay is active. Update
the files, then reboot. After the reboot, the overlay uses the updated
read-only root as its lower layer.

A simpler option for a temporary test is to copy files to `/` and run
the init script. Writes to `/` go to the tmpfs upper layer, so they are
lost on reboot.

`sysdrv/tools/board/buildroot/luckfox_pico_msd_defconfig` selects BusyBox
mdev, `ntp`, `openssh`, and `libmd` (and keeps `ifupdown-scripts` off). The
CA bundle at `/etc/ssl/certs/ca-certificates.crt` is installed by the
overlay. The kernel defconfig `luckfox_rv1106_linux_defconfig` enables
`CONFIG_OVERLAY_FS` and `CONFIG_TMPFS_XATTR` for the root overlay. The SDK
`boardtools` stage adds `ubiattach`, `ubiformat`, and `ubimkvol` (mtd-utils)
to the rootfs for SPI NAND.

The overlay `overlay-luckfox-buildroot-msd` holds the BusyBox init scripts
(`S40network`, `S45led`, `S49time-sync`, `S50sshd`, `S90crond`, `S99msdhttp`),
`/etc/inittab`, `/etc/fstab`, `/etc/mdev.conf`, `/etc/ntp.conf`,
`/etc/crontabs/root`, `/etc/network/interfaces`, `/etc/ssh/sshd_config`, and
the helper scripts in `/usr/libexec` (including `root-overlay-init`) and
`/usr/sbin/netconfig`. `luckfox-buildroot-msd-post.sh`
copies the binary from `output/out/app_out/bin/msd_http` into the rootfs
`/usr/bin/msd_http`, sets script modes, and prepares the runtime files. The
app build also builds the static OpenSSL library in
`sysdrv/tools/board/toolkits/openssl` when it is not present.

## Limits

- `http://`, `https://`, and `file://` URLs are supported. HTTPS checks the
  server certificate and host name against the system CA bundle. It uses
  OpenSSL 1.1.1 from the SDK, built statically into `msd_http`. Redirects
  between HTTP and HTTPS are followed. The control web server on port 8080
  is still plain HTTP.
- `file://` accepts an absolute path on the board: `file:///path/to/file`
  or `file://localhost/path/to/file`. The path must be a readable regular
  file, and it is mounted read-only. Percent escapes such as `%20` in the
  path are decoded. The path is limited to 1023 bytes. Changes to the file
  while mounted are not supported.
- The control server has no login/password. Use it on a trusted LAN only.
- The HTTP server must support `Range` requests for efficient streaming. A
  server that ignores `Range` still works, but each read downloads from the
  start of the file.
- Mounting blocks the control server while the URL is probed (up to 20 s
  connect/read timeout per HTTP request).
- CD-ROM mode needs an ISO9660 or UDF filesystem. Media smaller than 300 CD
  sectors (~600 KB) is rejected. Images of 2.2 GiB or more are exposed to
  the PC as DVD-ROM, with 2048-byte sectors. This lets Windows installation
  ISOs larger than 2.2 GiB boot; the kernel gadget driver includes the DVD
  emulation support.
- USB disk mode exposes the raw bytes with `cdrom=0` and `ro=1`. It supports
  raw `.img` files with a partition table and images larger than the CD-ROM
  limit. The PC must support the filesystem in the image. On 32-bit ARM, NBD
  limits the image size to 2 TiB (512-byte blocks).
- The host sees read-only media; writes are rejected. Booting an installed
  Windows from a disk image (Windows To Go) needs a writable disk, so it is
  not supported. Windows setup/PE from a CD-ROM or DVD image is read-only.
