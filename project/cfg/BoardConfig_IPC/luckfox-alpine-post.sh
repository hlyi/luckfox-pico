#!/bin/bash

#function copy_data() {
	# for writable, package them to userdata parition
#	mkdir -p $RK_PROJECT_PACKAGE_USERDATA_DIR
	#cp -r $RK_PROJECT_PATH_APP/userdata/* $RK_PROJECT_PACKAGE_USERDATA_DIR
#}

function change_mode() {
    for f in etc/init.d/ubiattach etc/local.d/crond.start usr/bin/iomux etc/init.d/msdhttp; do
        [ -f $RK_PROJECT_PACKAGE_ROOTFS_DIR/$f ] && chmod +x $RK_PROJECT_PACKAGE_ROOTFS_DIR/$f
    done
    # Alpine base tar omits /var; create dirs needed by sshd, crond, msd_http.
    mkdir -p $RK_PROJECT_PACKAGE_ROOTFS_DIR/var/log
    mkdir -p $RK_PROJECT_PACKAGE_ROOTFS_DIR/var/empty
    mkdir -p $RK_PROJECT_PACKAGE_ROOTFS_DIR/var/spool/cron
    mkdir -p $RK_PROJECT_PACKAGE_ROOTFS_DIR/lib/modules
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
