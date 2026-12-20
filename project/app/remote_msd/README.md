# msd_http - remote media as USB CD-ROM or disk

`msd_http` makes an image served over HTTP appear on the PC as a read-only
USB CD-ROM or USB disk.
It is built for Luckfox Pico Pro Max (RV1106, Alpine Linux).

The firmware rootfs is read-only: `msd_http` has no config file. It runs a
tiny web control server (port 8080) where you enter the image URL. Runtime
files go to tmpfs.

## How it works

```
browser --> control web server (port 8080) --> msd_http session
HTTP server  <-- Range GETs --  msd_http  <-- /dev/nbd0 --  usb gadget  --USB-->  PC
```

1. The control server accepts a URL from the web page (`POST /mount`).
2. `msd_http` asks the URL for the media size (`HEAD`, or `Range: bytes=0-0`).
3. It serves the URL as a read-only NBD device (`/dev/nbd0`). NBD reads are
   turned into HTTP Range requests. A small block cache (default 64 KB blocks,
   4 MB total) hides HTTP latency from the USB host.
4. It configures the USB mass storage gadget in configfs with
   `lun.0/file=/dev/nbd0`, `ro=1`, and `cdrom=1` (CD-ROM) or `cdrom=0`
   (disk). Then it binds the gadget to the UDC.
5. The RJ45 port is brought up on `eth0` with DHCP by Alpine networking
   (`/etc/network/interfaces`).

Kernel options used in `luckfox_rv1106_linux_defconfig`:
`CONFIG_BLK_DEV_NBD=y`, `CONFIG_USB_CONFIGFS=y`,
`CONFIG_USB_CONFIGFS_MASS_STORAGE=y`, `CONFIG_CONFIGFS_FS` (selected by
`USB_LIBCOMPOSITE`). RNDIS is disabled.

## Control web server

At boot, the OpenRC service `/etc/init.d/msdhttp` starts `msd_http web` on
port 8080.

Open `http://<device-ip>:8080/` in a browser:

- Select **CD-ROM** for an ISO/UDF image, or **USB disk** for a raw `.img`
  image.
- Enter an image URL and press **Mount**. If media is already mounted, it is
  replaced.
- Press **Unmount** to remove the media from the PC.

HTTP endpoints (also usable with `curl`):

| Method   | Path             | Action                                              |
|----------|------------------|-----------------------------------------------------|
| GET      | `/`              | HTML control page                                   |
| GET      | `/status`        | JSON status (`idle`, or `mounted` with mode, URL, and size) |
| POST     | `/mount`         | body `url=<urlencoded image url>` and optional `mode=cdrom` or `mode=disk` |
| GET      | `/mount?url=...` | same as POST (URL-encoded)                          |
| POST/GET | `/stop`          | unmount and teardown the USB gadget                 |

If `mode` is missing, the server uses `--disk` as its default (normally
CD-ROM).

Examples:

```sh
curl http://192.168.0.10:8080/status
curl -X POST --data-urlencode "url=http://192.168.1.10/images/ubuntu.iso" \
     http://192.168.0.10:8080/mount
curl -X POST -d "mode=disk" \
     --data-urlencode "url=http://192.168.1.10/images/disk.img" \
     http://192.168.0.10:8080/mount
curl -X POST http://192.168.0.10:8080/stop
```

On the board:

```sh
/etc/init.d/msdhttp start    # start control server (also runs at boot)
/etc/init.d/msdhttp stop
/etc/init.d/msdhttp status
```

Logs go to `/run/msd_http.log`.

### One-shot mode (no web server)

```sh
/usr/bin/msd_http serve http://192.168.1.10/images/ubuntu.iso
    [--dev /dev/nbd0] [--name msd] [--chunk-kb 64] [--cache-kb 4096]
    [--pidfile /var/run/msd_http.pid] [--logfile /run/msd_http.log]
    [--connect-timeout 30] [--disk] [-d]
```

Add `--disk` to expose the image as a read-only USB disk instead of a
CD-ROM. In web mode, `--disk` sets the default selection.

## Read-only rootfs

`/etc/fstab` mounts `ubi0:rootfs` as `ro,noatime`. `msd_http` writes only to
kernel interfaces (`/sys/kernel/config`, `/dev/nbd0`, `/dev/null`), the PID
file, and the log file.

Runtime files use tmpfs:

| Path | Use |
|------|-----|
| `/run` | tmpfs. Holds `msd_http.pid`, `msd_http.log`, and `resolv.conf`. `/var/run` links to `/run`. |
| `/tmp` | tmpfs, mode `1777`. |
| `/etc/resolv.conf` | Symlink to `../run/resolv.conf`. `udhcpc` writes DNS to `/run/resolv.conf` (`RESOLV_CONF` in `/etc/udhcpc/udhcpc.conf`). |

`luckfox-alpine-post.sh` prepares the rootfs for read-only use:

- Creates `/tmp`, `/var/log`, `/var/empty`, `/var/spool/cron`, and `/lib/modules`.
- Links `/var/run` to `/run` and `/var/spool/cron/crontabs` to `/etc/crontabs`.
- Links `/etc/resolv.conf` to `/run/resolv.conf`.
- Generates SSH host keys in `/etc/ssh/ssh_host_*` if they are missing.
- Clears `/etc/modules`, because the drivers are built in.
- Installs `/usr/bin/msd_http`.

The log is lost on reboot. All devices built from the same rootfs share the
same SSH host keys. To make new keys, remove
`output/out/rootfs_uclibc_rv1106/etc/ssh/ssh_host_*` and run
`./build.sh firmware`.

## Build

```sh
# Board config: BoardConfig-SPI_NAND-Alpine-RV1106_Luckfox_Pico_Pro_Max-IPC.mk
./build.sh app       # builds project/app/remote_msd -> /usr/bin/msd_http (static)
./build.sh firmware  # adds the overlay and installs msd_http into the rootfs
```

The overlay `overlay-luckfox-remote-msd` is added to `RK_POST_OVERLAY` in the
Alpine Pro Max board config. `overlay-luckfox-alpine-spi_nand` holds the
read-only `fstab`, `inittab`, and `udhcpc.conf`. `luckfox-alpine-post.sh`
copies the binary from `output/out/app_out/bin/msd_http` into the rootfs
`/usr/bin/msd_http` and prepares the runtime files.

## Limits

- Only `http://` URLs are supported; `https://` needs a TLS library.
- The control server has no login/password. Use it on a trusted LAN only.
- The HTTP server must support `Range` requests for efficient streaming. A
  server that ignores `Range` still works, but each read downloads from the
  start of the file.
- Mounting blocks the control server while the URL is probed (up to 20 s
  connect/read timeout per HTTP request).
- CD-ROM mode needs an ISO9660 or UDF filesystem. The size is limited to
  about 700 MB by the USB mass storage gadget (2048-byte sectors,
  256*60*75 - 1 max). Media smaller than 300 CD sectors (~600 KB) is
  rejected.
- USB disk mode exposes the raw bytes with `cdrom=0` and `ro=1`. It supports
  raw `.img` files with a partition table and images larger than 700 MB. The
  PC must support the filesystem in the image. On 32-bit ARM, NBD limits the
  image size to 2 TiB (512-byte blocks).
- The host sees read-only media; writes are rejected.
