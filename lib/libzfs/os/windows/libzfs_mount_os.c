// SPDX-License-Identifier: CDDL-1.0
/*
 * This file and its contents are supplied under the terms of the
 * Common Development and Distribution License ("CDDL"), version 1.0.
 * You may only use this file in accordance with the terms of version
 * 1.0 of the CDDL.
 *
 * A full copy of the text of the CDDL should have accompanied this
 * source.  A copy of the CDDL is also available via the Internet at
 * https://opensource.org/license/CDDL-1.0.
 */

/*
 * Copyright 2015 Nexenta Systems, Inc.  All rights reserved.
 * Copyright (c) 2005, 2010, Oracle and/or its affiliates. All rights reserved.
 * Copyright (c) 2014, 2019 by Delphix. All rights reserved.
 * Copyright 2016 Igor Kozhukhov <ikozhukhov@gmail.com>
 * Copyright 2017 RackTop Systems.
 * Copyright (c) 2018 Datto Inc.
 * Copyright 2018 OmniOS Community Edition (OmniOSce) Association.
 */

#include <ctype.h>
#include <Shlobj.h>
#include <winioctl.h>

#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <libintl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <zone.h>
#include <sys/mntent.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <sys/dsl_crypt.h>
#include <sys/zfs_mount.h>
#include <libzfs.h>

#include "libzfs_impl.h"

#include <sys/zfs_ioctl.h>

// #define	DEBUG

HANDLE
ZFSCreateEvent(char *name)
{
	char eventName[MAX_PATH];
	snprintf(eventName, MAX_PATH, "Global\\MountComplete_{%s}", name);

	HANDLE hEvent = OpenEventA(EVENT_ALL_ACCESS, FALSE, eventName);
	if (hEvent == NULL) {
		// If the event doesn't exist, create it
		hEvent = CreateEventA(NULL, FALSE, FALSE, eventName);
	}
	return (hEvent);
}

/*
 * Where dir, the mountpoint of zhp, is in Windows: below the nearest mounted
 * ancestor whose mountpoint holds it, at the path that ancestor is really
 * mounted on. Its drive letter does not say that, an ancestor mounted on a
 * directory has one too. A mountpoint outside every ancestor goes on the drive
 * of the nearest mounted one, or C: if there is none.
 */
static void
windows_mount_path(zfs_handle_t *zhp, const char *dir, char *path,
    size_t pathlen)
{
	char name[ZFS_MAX_DATASET_NAME_LEN];
	char drive = '\0';
	char *slash;

	(void) strlcpy(name, zfs_get_name(zhp), sizeof (name));

	while ((slash = strrchr(name, '/')) != NULL) {
		struct mnttab entry;
		char at[MAXPATHLEN];
		char mountpoint[ZFS_MAXPROPLEN];
		zfs_handle_t *pzhp;
		int retry;

		*slash = '\0';

		/* The pool's drive letter might take a bit to settle. */
		retry = strchr(name, '/') == NULL ? 10 : 0;
		while (libzfs_mnttab_find(zhp->zfs_hdl, name, &entry) != 0 ||
		    !isalpha((unsigned char)entry.mnt_mountp[0]) ||
		    entry.mnt_mountp[1] != ':') {
			if (retry-- == 0) {
				entry.mnt_mountp = NULL;
				break;
			}
			Sleep(250);
		}
		if (entry.mnt_mountp == NULL)
			continue;

		/* "D:/a/" or, with more than one path, "D:/a/E:/" */
		(void) strlcpy(at, entry.mnt_mountp, sizeof (at));
		char *second = strchr(&at[2], ':');
		if (second != NULL)
			second[-1] = '\0';
		size_t len = strlen(at);
		while (len > 2 && at[len - 1] == '/')
			at[--len] = '\0';
		if (drive == '\0')
			drive = at[0];

		pzhp = make_dataset_handle(zhp->zfs_hdl, name);
		if (pzhp == NULL)
			continue;
		if (zfs_prop_get(pzhp, ZFS_PROP_MOUNTPOINT, mountpoint,
		    sizeof (mountpoint), NULL, NULL, 0, B_FALSE) != 0)
			mountpoint[0] = '\0';
		zfs_close(pzhp);

		len = strlen(mountpoint);
		if (len > 0 && mountpoint[len - 1] == '/')
			len--;
		if (mountpoint[0] != '/' || strncmp(dir, mountpoint, len) != 0)
			continue;
		if (dir[len] == '/') {
			(void) snprintf(path, pathlen, "\\??\\%s%s", at,
			    &dir[len]);
			return;
		}
		if (dir[len] == '\0')
			break;
	}

	(void) snprintf(path, pathlen, "\\??\\%c:%s",
	    drive == '\0' ? 'c' : drive, dir);
}

/*
 * if (zmount(zhp, zfs_get_name(zhp), mountpoint, MS_OPTIONSTR | flags,
 * MNTTYPE_ZFS, NULL, 0, mntopts, sizeof (mntopts)) != 0) {
 */
int
do_mount(zfs_handle_t *zhp, const char *dir, const char *optptr, int mflag)
{
	int ret = 0;
	int ispool = 0;
	char driveletter[100] = "off";
	int hasprop = 0;
	/* "c:\a\b" when mounting on a directory */
	char path[MAXPATHLEN] = "";

	/* Linux remounts to set atime etc. */
	if (strstr(optptr, MNTOPT_REMOUNT) != NULL)
		return (0);

	/* mount 'spec' "tank/joe" on path 'dir' "/home/joe". */
#ifdef DEBUG
	fprintf(stderr,
	    "zmount running, emulating Unix mount: '%s'\r\n",
	    dir);
	fflush(stderr);
#endif
	zfs_cmd_t zc = { "\0" };

	if (zhp) {
		if (zhp->zpool_hdl &&
		    strcmp(zpool_get_name(zhp->zpool_hdl),
		    zfs_get_name(zhp)) == 0)
			ispool = 1;

		ret = zfs_prop_get(zhp, ZFS_PROP_DRIVELETTER, driveletter,
		    sizeof (driveletter), NULL, NULL, 0, B_FALSE);

		hasprop = ret ? 0 : 1;
		if (!ret &&
		    strncmp("-", driveletter, sizeof (driveletter)) == 0)
			hasprop = 0;
	}
	/*
	 * if !hasprop and ispool -> hasprop=1 & driveletter=on
	 * if hasprop = on -> driveletter = ?
	 * if hasprop = off
	 */
	if (!hasprop && ispool) {
		strcpy(driveletter, "on");
		hasprop = 1;
	}
	if (strcmp("off", driveletter) == 0)
		hasprop = 0;
	else if (strcmp("on", driveletter) == 0)
		strcpy(driveletter, "?");

	(void) strlcpy(zc.zc_name, zhp->zfs_name, sizeof (zc.zc_name));
	(void) strlcpy(zc.zc_value, dir, sizeof (zc.zc_value));

	// Make sure we get a fresh view
	libzfs_mnttab_cache(zhp->zfs_hdl, B_FALSE);

	if (zhp->zfs_type != ZFS_TYPE_SNAPSHOT) {
		/*
		 * If hasprop is set, use 'driveletter' and ignore mountpoint
		 * path. if !hasprop && rootds same
		 */
		if (hasprop) {
			/* We just pass "\\??\\X:" to kernel. */
			snprintf(zc.zc_value, sizeof (zc.zc_value), "\\??\\%c:",
			    tolower(driveletter[0]));
		} else {
			/* We are to mount with path. */
			windows_mount_path(zhp, dir, zc.zc_value,
			    sizeof (zc.zc_value));

			/*
			 * The driver creates only the last directory, so make
			 * those above it here. A failure shows after the
			 * mount. The ANSI calls are on purpose: the
			 * driver reads these bytes in the ANSI code page too.
			 */
			(void) strlcpy(path, zc.zc_value + strlen("\\??\\"),
			    sizeof (path));
			char *slash = strrchr(path, '/');
			if (slash != NULL && slash - path > 2) {
				*slash = '\0';
				(void) mkdirp(path, 0755);
				*slash = '/';
			}
		} // has driveletter prop

	} else {
		/* snapshot */
		snprintf(zc.zc_value, sizeof (zc.zc_value), "\\??\\%s",
		    dir);
		zc.zc_cleanup_fd = MNT_RDONLY;
	}

	fprintf(stderr,
	    "sending mountpoint: '%s'\r\n",
	    zc.zc_value);
	fflush(stderr);

	/* Convert Unix slash to Win32 backslash */
	for (int i = 0; zc.zc_value[i]; i++)
		if (zc.zc_value[i] == '/')
			zc.zc_value[i] = '\\'; /* "\\??\\c:\\BOOM\\lower" */
#ifdef DEBUG
	fprintf(stderr, "zmount(%s,'%s') hasprop %d ispool %d\n",
	    zhp->zfs_name, zc.zc_value, hasprop, ispool);
	fflush(stderr);
#endif

	HANDLE h = ZFSCreateEvent(zc.zc_name);

	ret = zfs_ioctl(zhp->zfs_hdl, ZFS_IOC_MOUNT, &zc);
	/* zfs_ioctl returns -1 on failure; translate to the actual errno */
	if (ret != 0)
		ret = errno ? errno : EIO;

	if (ret == 0) {

#ifdef DEBUG
		fprintf(stderr, "waiting ... \n");
		fflush(stderr);
#endif
		// Wait for kernel to signal mount is completed.
		DWORD waitResult = 0;
		if (h) {
			waitResult = WaitForSingleObject(h, 10 * 1000);
			CloseHandle(h);
		}

#ifdef DEBUG
		fprintf(stderr, "kernel said wait is over %d\n", waitResult);
		fflush(stderr);
#endif

		/* The mount succeeds even if the directory was not made. */
		if (path[0] != '\0') {
			DWORD attr = GetFileAttributesA(path);

			if (attr == INVALID_FILE_ATTRIBUTES ||
			    (attr & FILE_ATTRIBUTE_REPARSE_POINT) == 0)
				fprintf(stderr, "'%s' is mounted, but '%s' "
				    "could not be created to reach it\r\n",
				    zhp->zfs_name, path);
		}

		/*
		 * Tell Explorer we have a new drive
		 * Whats the deal here with this header file -
		 * did not like to be included.
		 * #include <Shlobj.h>
		 */
		struct mnttab entry;

		/* Locate this mount */
		if (libzfs_mnttab_find(zhp->zfs_hdl, zhp->zfs_name,
		    &entry) == 0) {
			/*
			 * If we get a driveletter, we tell Explorer.
			 * Otherwise not required.
			 */
			if (entry.mnt_mountp[1] == ':') { // "E:\ " -> "E:"
				entry.mnt_mountp[2] = 0;
				SHChangeNotify(SHCNE_DRIVEADD, SHCNF_PATH,
				    entry.mnt_mountp, NULL);
			}
		}
	}

#ifdef DEBUG
	fprintf(stderr, "zmount(%s,%s) returns %d\n",
	    zhp->zfs_name, dir, ret);

	fprintf(stderr, "'%s' mounted on %s\r\n", zc.zc_name, zc.zc_value);
#endif
	/*
	 * For BOOM, we get back
	 * "\\Device\\Volume{0b1bb601-af0b-32e8-a1d2-54c167af6277}\\"
	 * which is the volume name, and the FS device attached to it is:
	 * "\\\??\\\Volume{7cc383a0-beac-11e7-b56d-02150b22a130}"
	 * and if change that to
	 * "\\\\?\\Volume{7cc383a0-beac-11e7-b56d-02150b22a130}\\";
	 *  we can use GetVolumePathNamesForVolumeName()
	 * to get back "\\DosDevices\\E".
	 */

	return (ret);
}


static int
do_unmount_impl(zfs_handle_t *zhp, const char *mntpt, int flags)
{
	int ret = 0;

	/* mount 'spec' "tank/joe" on path 'dir' "/home/joe". */
	fprintf(stderr, "zunmount(%s,%s) running\r\n",
	    zhp->zfs_name, mntpt);
	fflush(stderr);
	zfs_cmd_t zc = { "\0" };

	(void) strlcpy(zc.zc_name, zhp->zfs_name, sizeof (zc.zc_name));
	(void) strlcpy(zc.zc_value, mntpt, sizeof (zc.zc_value));

	ret = zfs_ioctl(zhp->zfs_hdl, ZFS_IOC_UNMOUNT, &zc);
	/* zfs_ioctl returns -1 on failure; translate to the actual errno */
	if (ret != 0)
		ret = errno ? errno : EIO;

	if (!ret) {
		/*
		 * if mountpoint is a folder, we need to turn it back
		 * from JUNCTION to a real folder
		 */
		char mtpt_prop[ZFS_MAXPROPLEN];
		char driveletter[MAX_PATH];
		/* snapshots dont have mountpoint property */
		if (zfs_prop_get(zhp, ZFS_PROP_MOUNTPOINT, mtpt_prop,
		    sizeof (mtpt_prop), NULL, NULL, 0, B_FALSE) == 0) {
			verify(zfs_prop_get(zhp, ZFS_PROP_DRIVELETTER,
			    driveletter, sizeof (driveletter), NULL,
			    NULL, 0, B_FALSE) == 0);
			/*
			 * if mountpoint starts with '/' we assume that it is a
			 * path to a directory make sure we didn't mount as
			 * driveletter
			 */
			if (mtpt_prop && mtpt_prop[0] == '/' &&
			    (strstr(driveletter, "-") != 0 ||
			    strstr(driveletter, "off") != 0) &&
			    (mntpt && strstr(mntpt, ":\\") == 0)) {
				BOOL val = RemoveDirectoryA(mtpt_prop);
				if (!val) {
				} else {
					val = CreateDirectoryA(mtpt_prop, NULL);
				}

			}
		}
	}

	fprintf(stderr, "zunmount(%s,%s) returns %d\n",
	    zhp->zfs_name, mntpt, ret);

	return (ret);
}


void unmount_snapshots(zfs_handle_t *zhp, const char *mntpt, int flags);

int
do_unmount(zfs_handle_t *zhp, const char *mntpt, int flags)
{

	unmount_snapshots(zhp, mntpt, flags);

	return (do_unmount_impl(zhp, mntpt, flags));
}

/*
 * Given "/Volumes/BOOM" look for any lower mounts with ".zfs/snapshot/"
 * in them - issue unmount.
 */
void
unmount_snapshots(zfs_handle_t *zhp, const char *mntpt, int flags)
{
	struct mnttab entry;
	int len = strlen(mntpt);
	FILE *mnttab;

	if ((mnttab = fopen(MNTTAB, "re")) == NULL)
		return;

	while (getmntent(mnttab, &entry) == 0) {
		/* Starts with our mountpoint ? */
		if (strncmp(mntpt, entry.mnt_mountp, len) == 0) {
			/* The next part is "/.zfs/snapshot/" ? */
			if (strncmp("/.zfs/snapshot/", &entry.mnt_mountp[len],
			    15) == 0) {
				/* Unmount it */
				zfs_handle_t *szhp;
				szhp =	make_dataset_handle(zhp->zfs_hdl,
				    entry.mnt_special);
				if (szhp == NULL) {
					fprintf(stderr,
					    "Unable to unmount '%s'\r\n",
					    entry.mnt_special);
					continue;
				}

				do_unmount_impl(szhp, entry.mnt_mountp,
				    MS_FORCE);
				zfs_close(szhp);
			}
		}
	}
	fclose(mnttab);
}

int
zfs_mount_delegation_check(void)
{
	return ((geteuid() != 0) ? EACCES : 0);
}

/*
 * Windows has no equivalent to Linux's mount_setattr(2). As with FreeBSD
 * and macOS, fall back to a full remount: zfs_mount()'s option-building
 * logic reads the dataset's current properties fresh every time, so a
 * remount picks up whatever namespace property (atime, exec, setuid,
 * etc.) just changed without needing to translate nspflags into
 * individual mount flags.
 */
int
zfs_mount_setattr(zfs_handle_t *zhp, uint32_t nspflags)
{
	(void) nspflags;
	return (zfs_mount(zhp, MNTOPT_REMOUNT, 0));
}

static char *
zfs_snapshot_mountpoint(zfs_handle_t *zhp)
{
	char *dataset_name, *snapshot_mountpoint, *parent_mountpoint;
	libzfs_handle_t *hdl = zhp->zfs_hdl;
	zfs_handle_t *parent;
	char *r;

	dataset_name = zfs_strdup(hdl, zhp->zfs_name);
	if (dataset_name == NULL) {
		(void) fprintf(stderr, gettext("not enough memory"));
		return (NULL);
	}

	r = strrchr(dataset_name, '@');

	if (r == NULL) {
		(void) fprintf(stderr, gettext("snapshot '%s' "
		    "has no '@'\n"), zhp->zfs_name);
		free(dataset_name);
		return (NULL);
	}

	r[0] = 0;

	/* Open the dataset */
	if ((parent = zfs_open(hdl, dataset_name,
	    ZFS_TYPE_FILESYSTEM)) == NULL) {
		(void) fprintf(stderr,
		    gettext("unable to open parent dataset '%s'\n"),
		    dataset_name);
		free(dataset_name);
		return (NULL);
	}

	if (!zfs_is_mounted(parent, &parent_mountpoint)) {
		(void) fprintf(stderr,
		    gettext("parent dataset '%s' must be mounted\n"),
		    dataset_name);
		free(dataset_name);
		zfs_close(parent);
		return (NULL);
	}

	zfs_close(parent);

	/* Strip trailing slashes so path becomes "E:/.zfs/snapshot/snap" */
	{
		size_t mplen = strlen(parent_mountpoint);
		while (mplen > 1 && (parent_mountpoint[mplen - 1] == '/' ||
		    parent_mountpoint[mplen - 1] == '\\'))
			parent_mountpoint[--mplen] = '\0';
	}

	snapshot_mountpoint =
	    zfs_asprintf(hdl, "%s/.zfs/snapshot/%s",
	    parent_mountpoint, &r[1]);

	free(dataset_name);
	free(parent_mountpoint);

	return (snapshot_mountpoint);
}

/*
 * Mount a snapshot; called from "zfs mount dataset@snapshot".
 * Given "dataset@snapshot" construct mountpoint path of the
 * style "/mountpoint/dataset/.zfs/snapshot/$name/". Ensure
 * parent "dataset" is mounted, then issue mount for snapshot.
 */
int
zfs_snapshot_mount(zfs_handle_t *zhp, const char *options,
    int flags)
{
	int ret = 0;
	char *mountpoint;

	/*
	 * The automounting will kick in, and zed mounts it - so
	 * we temporarily disable it
	 */
	uint64_t automount = 0;
	uint64_t saved_automount = 0;
	size_t len = sizeof (automount);
	size_t slen = sizeof (saved_automount);

	if (zfs_is_mounted(zhp, NULL)) {
		return (EBUSY);
	}

	mountpoint = zfs_snapshot_mountpoint(zhp);
	if (mountpoint == NULL)
		return (EINVAL);

	ret = zfs_mount_at(zhp, options, MS_RDONLY | flags,
	    mountpoint);

	/* If zed is running, it can mount it before us */
	if (ret == -1 && errno == EINVAL)
		ret = 0;

	if (ret == 0) {
		(void) fprintf(stderr,
		    gettext("ZFS: snapshot mountpoint '%s'\n"),
		    mountpoint);
	}

	free(mountpoint);

	return (ret);
}

int
zfs_snapshot_unmount(zfs_handle_t *zhp, int flags)
{
	int ret = 0;
	char *mountpoint;

	if (!zfs_is_mounted(zhp, NULL)) {
		return (ENOENT);
	}

	mountpoint = zfs_snapshot_mountpoint(zhp);
	if (mountpoint == NULL)
		return (EINVAL);

	ret = zfs_unmount(zhp, mountpoint, flags);

	free(mountpoint);

	return (ret);
}

/*
 * The Windows disk of a zvol reports the dataset name as its serial
 * number. Find its PhysicalDrive number, or return B_FALSE if the zvol has
 * no disk (not attached).
 */
static boolean_t
zvol_find_disknumber(const char *name, DWORD *disknum)
{
	DWORD n;

	for (n = 0; n < 128; n++) {
		char path[64];
		char buf[1024];
		STORAGE_PROPERTY_QUERY query;
		STORAGE_DEVICE_DESCRIPTOR *desc;
		DWORD ret = 0;
		HANDLE h;
		char *serial;
		size_t len;

		(void) snprintf(path, sizeof (path), "\\\\.\\PhysicalDrive%lu",
		    n);
		h = CreateFileA(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE,
		    NULL, OPEN_EXISTING, 0, NULL);
		if (h == INVALID_HANDLE_VALUE)
			continue;

		memset(&query, 0, sizeof (query));
		query.PropertyId = StorageDeviceProperty;
		query.QueryType = PropertyStandardQuery;
		memset(buf, 0, sizeof (buf));
		if (!DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY,
		    &query, sizeof (query), buf, sizeof (buf), &ret, NULL)) {
			CloseHandle(h);
			continue;
		}
		CloseHandle(h);

		desc = (STORAGE_DEVICE_DESCRIPTOR *)buf;
		if (desc->SerialNumberOffset == 0 ||
		    desc->SerialNumberOffset >= sizeof (buf))
			continue;

		serial = buf + desc->SerialNumberOffset;
		len = strlen(serial);
		while (len > 0 && serial[len - 1] == ' ')
			serial[--len] = '\0';
		if (strcmp(serial, name) == 0) {
			*disknum = n;
			return (B_TRUE);
		}
	}
	return (B_FALSE);
}

/*
 * Volumes that were locked and dismounted for an export. They stay locked
 * until zpool exits, so nothing can mount them again before the zvol goes.
 */
#define	ZVOL_LOCKED_MAX	64
static HANDLE zvol_locked[ZVOL_LOCKED_MAX];
static int zvol_nlocked = 0;

static void
zvol_unlock_all(void)
{
	while (zvol_nlocked > 0)
		CloseHandle(zvol_locked[--zvol_nlocked]);
}

/*
 * Lock and dismount every volume that lives on the disk of the zvol "name".
 * Returns EBUSY if Windows refuses, e.g. files are open on it.
 */
static int
zvol_dismount_volumes(const char *name, DWORD disknum)
{
	char volname[MAX_PATH];
	HANDLE find;
	int err = 0;

	find = FindFirstVolumeA(volname, sizeof (volname));
	if (find == INVALID_HANDLE_VALUE)
		return (0);

	do {
		union {
			VOLUME_DISK_EXTENTS ext;
			char pad[1024];
		} u;
		DWORD ret = 0;
		DWORD i;
		boolean_t ours = B_FALSE;
		size_t len = strlen(volname);
		HANDLE h;

		/* "\\?\Volume{guid}\" opens as a volume without the slash */
		if (len > 0 && volname[len - 1] == '\\')
			volname[len - 1] = '\0';

		h = CreateFileA(volname, GENERIC_READ | GENERIC_WRITE,
		    FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
		    0, NULL);
		if (h == INVALID_HANDLE_VALUE)
			continue;

		memset(&u, 0, sizeof (u));
		if (DeviceIoControl(h, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS,
		    NULL, 0, &u, sizeof (u), &ret, NULL) ||
		    GetLastError() == ERROR_MORE_DATA) {
			for (i = 0; i < u.ext.NumberOfDiskExtents; i++) {
				if (u.ext.Extents[i].DiskNumber == disknum)
					ours = B_TRUE;
			}
		}

		if (!ours) {
			CloseHandle(h);
			continue;
		}

		if (zvol_nlocked >= ZVOL_LOCKED_MAX ||
		    !DeviceIoControl(h, FSCTL_LOCK_VOLUME, NULL, 0, NULL, 0,
		    &ret, NULL) ||
		    !DeviceIoControl(h, FSCTL_DISMOUNT_VOLUME, NULL, 0, NULL,
		    0, &ret, NULL)) {
			(void) fprintf(stderr,
			    "volume of zvol '%s' is in use\n", name);
			CloseHandle(h);
			err = EBUSY;
			break;
		}
		zvol_locked[zvol_nlocked++] = h;
	} while (FindNextVolumeA(find, volname, sizeof (volname)));

	FindVolumeClose(find);
	return (err);
}

struct zvol_export_arg {
	int za_err;
};

static int
zvol_export_cb(zfs_handle_t *zhp, void *data)
{
	struct zvol_export_arg *za = data;
	DWORD disknum;

	if (za->za_err == 0 && zfs_get_type(zhp) == ZFS_TYPE_VOLUME &&
	    zvol_find_disknumber(zfs_get_name(zhp), &disknum))
		za->za_err = zvol_dismount_volumes(zfs_get_name(zhp),
		    disknum);

	zfs_close(zhp);
	return (0);
}

/*
 * Called at the start of zpool_disable_datasets(), before any dataset is
 * unmounted. A zvol is open for as long as its disk exists, so ask Windows
 * to dismount what is on the zvols: if it refuses, the pool is busy. The
 * volumes stay locked until zpool exits and the kernel drops its hold on the
 * zvols when the export starts.
 */
int
zpool_disable_volumes_os(zpool_handle_t *zhp, boolean_t force)
{
	struct zvol_export_arg za = { 0 };
	zfs_handle_t *root;

	(void) force;

	root = zfs_open(zhp->zpool_hdl, zpool_get_name(zhp),
	    ZFS_TYPE_FILESYSTEM);
	if (root == NULL)
		return (0);

	(void) zfs_iter_dependents(root, B_FALSE, zvol_export_cb, &za);
	zfs_close(root);

	if (za.za_err != 0) {
		zvol_unlock_all();
		errno = za.za_err;
		return (-1);
	}
	return (0);
}

/* Called from the tail end of zpool_disable_datasets() */
void
zpool_disable_datasets_os(zpool_handle_t *zhp, boolean_t force)
{
	(void) zhp, (void) force;
}

/* Called from the tail end of zfs_unmount() */
void
zpool_disable_volume_os(const char *name)
{
	(void) name;
}
