#!/bin/bash

function change_mode() {
    local rootfs="$RK_PROJECT_PACKAGE_ROOTFS_DIR"

    for f in \
        etc/init.d/S40network \
        etc/init.d/S45led \
        etc/init.d/S49time-sync \
        etc/init.d/S50sshd \
        etc/init.d/S90crond \
        etc/init.d/S99msdhttp \
        usr/libexec/eth-mac \
        usr/libexec/led-link \
        usr/libexec/network-config \
        usr/libexec/root-overlay-init \
        usr/libexec/sd-automount \
        usr/libexec/ssh-setup \
        usr/libexec/time-sync \
        usr/sbin/netconfig \
        usr/share/udhcpc/default.script; do
        [ -f "$rootfs/$f" ] && chmod +x "$rootfs/$f"
    done

    # Buildroot creates /var and /run at build time; make sure runtime paths exist.
    # The root-overlay mountpoints live under /run so the /run tmpfs hides them.
    mkdir -p "$rootfs/var/log" "$rootfs/var/empty" "$rootfs/var/spool/cron" \
        "$rootfs/var/lock" "$rootfs/lib/modules" "$rootfs/tmp" \
        "$rootfs/run/lock/subsys" \
        "$rootfs/run/root-lower" "$rootfs/run/root-upper" \
        "$rootfs/run/root-new" "$rootfs/run/root-old" \
        "$rootfs/userdata" "$rootfs/mnt/sdcard" \
        "$rootfs/etc/crontabs" \
        "$rootfs/etc/periodic/15min" "$rootfs/etc/periodic/hourly" \
        "$rootfs/etc/periodic/daily" "$rootfs/etc/periodic/weekly" \
        "$rootfs/etc/periodic/monthly"
    chmod 1777 "$rootfs/tmp"
    chmod 755 "$rootfs/var/empty" "$rootfs/userdata" "$rootfs/mnt/sdcard"

    # Replace the BusyBox init symlink with an init wrapper. The wrapper
    # mounts the read-only UBIFS root under a tmpfs overlay, pivots to it,
    # then starts BusyBox init.
    rm -f "$rootfs/sbin/init"
    cp -f "$rootfs/usr/libexec/root-overlay-init" "$rootfs/sbin/init"
    chmod 755 "$rootfs/sbin/init"

    # Runtime state on tmpfs.
    rm -rf "$rootfs/var/run"
    ln -s ../run "$rootfs/var/run"
    rm -rf "$rootfs/var/spool/cron/crontabs"
    ln -s ../../../etc/crontabs "$rootfs/var/spool/cron/crontabs"
    rm -f "$rootfs/etc/resolv.conf"
    ln -s ../run/resolv.conf "$rootfs/etc/resolv.conf"

    # msd_http uses /etc/ssl/cert.pem, ca-certificates installs ca-certificates.crt.
    if [ -f "$rootfs/etc/ssl/certs/ca-certificates.crt" ] && [ ! -e "$rootfs/etc/ssl/cert.pem" ]; then
        ln -s certs/ca-certificates.crt "$rootfs/etc/ssl/cert.pem"
    fi

    # Keep SSH config and host keys on writable /userdata. The rootfs keeps
    # defaults in /etc/ssh.default; /etc/ssh links to /userdata/etc/ssh.
    if [ -d "$rootfs/etc/ssh" ] && [ ! -L "$rootfs/etc/ssh" ]; then
        rm -rf "$rootfs/etc/ssh.default"
        mv "$rootfs/etc/ssh" "$rootfs/etc/ssh.default"
    fi
    if [ -f "$rootfs/etc/ssh.default/sshd_config" ]; then
        rm -f "$rootfs/etc/ssh.default"/ssh_host_*
        sed -i 's/^#\?PermitRootLogin .*/PermitRootLogin yes/; s/^#\?PasswordAuthentication .*/PasswordAuthentication yes/' \
            "$rootfs/etc/ssh.default/sshd_config"
    fi
    rm -f "$rootfs/etc/ssh"
    ln -s /userdata/etc/ssh "$rootfs/etc/ssh"

    # The SDK uClibc toolchain has no SHA-256/SHA-512 crypt support, so the
    # default Buildroot $5$ hash can never match. Use the MD5 crypt hash for
    # the root password 'yizusbdisk'.
    if [ -f "$rootfs/etc/shadow" ]; then
        sed -i 's|^root:[^:]*:|root:$1$yizusbdi$4MdVPEj8MeC9/Fsysw4h./:|' \
            "$rootfs/etc/shadow"
    fi

    # Drivers are built in; clear stock module list to skip modprobe.
    : > "$rootfs/etc/modules"

    # Never start the SDK OEM launcher (no oem partition in this image) or
    # Buildroot's ntp daemon (S49time-sync handles NTP instead).
    rm -f "$rootfs/etc/init.d/S21appinit"
    rm -f "$rootfs/etc/init.d/S49ntp"
    rm -f "$rootfs/etc/init.d/S48sntp"

    # Do not start unused SDK/BusyBox services: eudev (mdev is used),
    # adbd RNDIS gadget (conflicts with msd_http USB gadget), telnetd, or the
    # Rockchip test auto-reboot hook.
    rm -f "$rootfs/etc/init.d/S10udev"
    rm -f "$rootfs/etc/init.d/S50usbdevice"
    rm -f "$rootfs/etc/init.d/S50telnet"
    rm -f "$rootfs/etc/init.d/S99_auto_reboot"

    if [ -x "$RK_PROJECT_PATH_APP/bin/msd_http" ]; then
        mkdir -p "$rootfs/usr/bin"
        cp -f "$RK_PROJECT_PATH_APP/bin/msd_http" "$rootfs/usr/bin/msd_http"
        chmod +x "$rootfs/usr/bin/msd_http"
    fi
}

#=========================
# post
#=========================
change_mode
