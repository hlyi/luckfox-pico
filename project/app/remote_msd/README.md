# msd_http - remote media as USB CD-ROM or disk

`msd_http` makes an image served over HTTP appear on the PC as a read-only
USB CD-ROM or USB disk.
It is built for Luckfox Pico Pro Max (RV1106, Alpine Linux).

The firmware rootfs is read-only. `msd_http` runs a tiny web control server
(port 8080) with a JavaScript page for saved image URLs. Saved configuration
is loaded from the writable `/userdata` partition. The page writes changes
only when you press **Save configuration**; mounting does not save
configuration. Runtime files go to tmpfs.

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

- The mount mode belongs to each image. The **Mode** column shows the mode
  for each image.
- The URL table has columns for selection, **Name**, **Mode**, URL, and
  **Edit** / **Delete**.
- Enter a name, image URL, and **Mode**, then press **Add URL**. The mode
  options are **Auto (from file type)**, **CD-ROM**, and **USB disk**. Auto
  uses the URL file extension: `.iso` and `.udf` use **CD-ROM**; all other
  files use **USB disk**. The selected mode is stored in the configuration.
- Press **Edit** on a row to change the name, mode, or URL of that entry.
  Press **Apply edit** to update the page list, then **Save configuration**
  to write it to `/userdata`.
- Select one row and press **Mount selected URL**. The mount uses the mode
  recorded for that image. If media is already mounted, it is replaced.
- Press **Save configuration** to write the URL list, modes, and `last_used`
  to `/userdata`.
- Press **Unmount** to remove the media from the PC.

The page loads `/app.js` from the board. The script reads JSON from
`/api/config` and updates the table.

HTTP endpoints (also usable with `curl`):

| Method   | Path             | Action                                              |
|----------|------------------|-----------------------------------------------------|
| GET      | `/`              | HTML control page                                   |
| GET      | `/app.js`        | JavaScript for the control page                     |
| GET      | `/api/config`    | JSON saved configuration (`urls` and `last_used`)   |
| POST     | `/api/config`    | validate and save JSON configuration to `/userdata` |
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
curl -X POST http://192.168.0.10:8080/stop
curl http://192.168.0.10:8080/api/config
curl -X POST -H "Content-Type: application/json" \
     --data '{"urls":[{"name":"Ubuntu ISO","url":"http://192.168.1.10/images/ubuntu.iso","mode":"cdrom"}],"last_used":"http://192.168.1.10/images/ubuntu.iso"}' \
     http://192.168.0.10:8080/api/config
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
CD-ROM. In web mode, each image entry sets its own mode.

## Read-only rootfs and writable userdata

`/etc/fstab` mounts `ubi0:rootfs` as `ro,noatime` and `ubi1:userdata` as
`rw,noatime`. `/etc/init.d/ubiattach` attaches the userdata MTD partition
(mtd5) before `localmount`. `msd_http` writes only to kernel interfaces
(`/sys/kernel/config`, `/dev/nbd0`, `/dev/null`), the PID file, and the log
file. It does not write `/userdata`.

### Saved configuration

`msd_http web` loads the last valid configuration on startup. It does not
auto-mount. The page stages URL list edits locally and writes them only when
you press **Save configuration**. Mounting does not write flash. It updates
`last_used` in memory only; press **Save configuration** to persist it.

The slot payload is JSON:

```json
{
  "urls": [
    {"name": "Ubuntu ISO", "url": "http://192.168.1.10/images/ubuntu.iso", "mode": "cdrom"}
  ],
  "last_used": "http://192.168.1.10/images/ubuntu.iso"
}
```

`urls` is the list of selectable images. Each entry has a user-specified
`name`, an `http://` URL, and a `mode` (`cdrom` or `disk`). The page writes
the mode you choose when you add or edit an entry. URL entries must be
unique. A configuration holds up to 128 entries. If `mode` is absent in a
stored config, the server sets it from the URL extension. `last_used` is
the URL selected by the page when it opens; it must match one entry.

The two-slot store uses fixed 32 KB records (`msd_http_cfg.a` and
`msd_http_cfg.b`) with a 20-byte header containing a magic value, sequence
number, payload length, and CRC32. The header is metadata; the payload is
the JSON above and is limited to 32748 bytes. On save:

1. The complete record is built and checked in `/run/config.tmp` (tmpfs).
2. The older slot is overwritten directly. No file is renamed on UBIFS.
3. The target file is synced with `fsync()`.

If power fails during the write, the other slot keeps the previous config.
The loader skips a slot with a bad CRC and uses the valid slot with the
highest sequence number. If the payload is unchanged, no flash write occurs.

If `/userdata` is not mounted, `msd_http` still runs, but it cannot load or
save configuration.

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
- Creates `/userdata` as the mount point.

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
`fstab`, `inittab`, `ubiattach` service, and `udhcpc.conf`. `luckfox-alpine-post.sh`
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
