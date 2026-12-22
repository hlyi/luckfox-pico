#!/bin/bash

#function copy_data() {
	# for writable, package them to userdata parition
#	mkdir -p $RK_PROJECT_PACKAGE_USERDATA_DIR
	#cp -r $RK_PROJECT_PATH_APP/userdata/* $RK_PROJECT_PACKAGE_USERDATA_DIR
#}

function change_mode() {
    for f in etc/init.d/ubiattach etc/init.d/networking etc/init.d/time-sync etc/init.d/ssh-setup etc/local.d/crond.start usr/bin/iomux etc/init.d/msdhttp usr/libexec/network-config usr/libexec/time-sync usr/libexec/sd-automount usr/libexec/ssh-setup usr/libexec/eth-mac usr/sbin/netconfig etc/network/if-up.d/resolv-conf; do
        [ -f $RK_PROJECT_PACKAGE_ROOTFS_DIR/$f ] && chmod +x $RK_PROJECT_PACKAGE_ROOTFS_DIR/$f
    done
    # Alpine base tar omits /var; create dirs needed by sshd, crond, msd_http.
    mkdir -p $RK_PROJECT_PACKAGE_ROOTFS_DIR/var/log
    mkdir -p $RK_PROJECT_PACKAGE_ROOTFS_DIR/var/empty
    mkdir -p $RK_PROJECT_PACKAGE_ROOTFS_DIR/var/spool/cron
    mkdir -p $RK_PROJECT_PACKAGE_ROOTFS_DIR/lib/modules
    mkdir -p $RK_PROJECT_PACKAGE_ROOTFS_DIR/tmp
    chmod 1777 $RK_PROJECT_PACKAGE_ROOTFS_DIR/tmp
    mkdir -p $RK_PROJECT_PACKAGE_ROOTFS_DIR/userdata
    chmod 755 $RK_PROJECT_PACKAGE_ROOTFS_DIR/userdata
    mkdir -p $RK_PROJECT_PACKAGE_ROOTFS_DIR/mnt/sdcard
    chmod 755 $RK_PROJECT_PACKAGE_ROOTFS_DIR/mnt/sdcard
    # DHCP writes the DNS config to /run (tmpfs) and /etc/resolv.conf links there.
    rm -f $RK_PROJECT_PACKAGE_ROOTFS_DIR/etc/resolv.conf
    ln -s ../run/resolv.conf $RK_PROJECT_PACKAGE_ROOTFS_DIR/etc/resolv.conf
    # Keep SSH config and host keys on writable /userdata. The rootfs keeps
    # read-only defaults in /etc/ssh.default; /etc/ssh links to /userdata/etc/ssh.
    # The ssh-setup service copies defaults and creates host keys at boot.
    if [ -d $RK_PROJECT_PACKAGE_ROOTFS_DIR/etc/ssh ] && [ ! -L $RK_PROJECT_PACKAGE_ROOTFS_DIR/etc/ssh ]; then
        rm -rf $RK_PROJECT_PACKAGE_ROOTFS_DIR/etc/ssh.default
        mv $RK_PROJECT_PACKAGE_ROOTFS_DIR/etc/ssh $RK_PROJECT_PACKAGE_ROOTFS_DIR/etc/ssh.default
    fi
    if [ -d $RK_PROJECT_PACKAGE_ROOTFS_DIR/etc/ssh.default ]; then
        rm -f $RK_PROJECT_PACKAGE_ROOTFS_DIR/etc/ssh.default/ssh_host_*
    fi
    rm -f $RK_PROJECT_PACKAGE_ROOTFS_DIR/etc/ssh
    ln -s /userdata/etc/ssh $RK_PROJECT_PACKAGE_ROOTFS_DIR/etc/ssh
    chmod 755 $RK_PROJECT_PACKAGE_ROOTFS_DIR/var/empty
    rm -rf $RK_PROJECT_PACKAGE_ROOTFS_DIR/var/run
    ln -s ../run $RK_PROJECT_PACKAGE_ROOTFS_DIR/var/run
    rm -f $RK_PROJECT_PACKAGE_ROOTFS_DIR/var/spool/cron/crontabs
    ln -s ../../../etc/crontabs $RK_PROJECT_PACKAGE_ROOTFS_DIR/var/spool/cron/crontabs
    # Drivers are built in; clear stock module list to skip modprobe.
    : > $RK_PROJECT_PACKAGE_ROOTFS_DIR/etc/modules
    if [ -x $RK_PROJECT_PATH_APP/bin/msd_http ]; then
        mkdir -p $RK_PROJECT_PACKAGE_ROOTFS_DIR/usr/bin
        cp -f $RK_PROJECT_PATH_APP/bin/msd_http $RK_PROJECT_PACKAGE_ROOTFS_DIR/usr/bin/msd_http
        chmod +x $RK_PROJECT_PACKAGE_ROOTFS_DIR/usr/bin/msd_http
    fi
}

#=========================
# post
#=========================
#remove_data
#copy_data
change_mode
#rewrite_script
