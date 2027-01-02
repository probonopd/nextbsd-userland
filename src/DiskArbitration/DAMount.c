/*
 * DAMount.c — the mount decision, mount points and /Volumes (E15 C5,
 * nextbsd-userland#195).
 *
 * Port of Apple's DAMount.c (DAMountWithArguments and its callback
 * stages, DAMountCreateMountPointWithAction, DAMountRemoveMountPoint,
 * DAMountGetPreference), the mount half of DAFileSystem.c and
 * __DAMainCreateMountPointFolder (DAMain.c), minus the APFS, TDM, FSKit,
 * UserFS and snapshot branches. The decision, in Apple's order:
 *
 *   1. automatic, and the bundle entry said autodiskmount=false (the EFI
 *      system partition): ECANCELED, nothing is mounted. NextBSD adds
 *      the boot partition of a disk NextBSD is on: a FAT volume sharing
 *      its disk with a FreeBSD slice or a FreeBSD ZFS or UFS partition
 *      (the Raspberry Pi's MBR firmware partition, which no bundle entry
 *      matches), as a Mac never mounts its startup disk's EFI partition.
 *   2. automatic, and nobody is at the console: deferred for removable and
 *      external media (Apple's defaults; internal media mount at boot).
 *      The console user is configd's State:/Users/ConsoleUser (#199,
 *      DASupport.c); a deferred volume mounts when somebody logs in
 *      (_DAConfigurationCallback, DAServer.c). AutomountDisksWithoutUser
 *      Login in autodiskmount.plist, or an /etc/fstab "auto" entry, skips
 *      the wait; NextBSD ships the plist with it set, since no login
 *      program publishes the console user yet. The volume belongs to the
 *      console user on removable and external media, to root otherwise
 *      (and so to root whenever nobody is logged in).
 *   3. media not writable: "ro" (Apple's rdonly).
 *   4. untrusted (removable, or external): Apple's nosuid,noowners,nodev,
 *      mapped onto NextBSD's mount(8):
 *        nosuid   -> nosuid
 *        nodev    -> nothing: the kernel has no MNT_NODEV and device nodes
 *                    exist only on devfs, so one on a FAT or UFS stick is
 *                    inert;
 *        noowners -> nothing: no MNT_IGNORE_OWNERSHIP; filesystems without
 *                    ownership get the console user's uid/gid and 755 from
 *                    DAMountHelper.c instead; foreign uids on a UFS stick
 *                    show through;
 *      plus two NextBSD choices Apple does not make, each a preference
 *      (DASupport.h): noatime (default on, flash writes) and noexec
 *      (default off, so programs on a stick still run).
 *   5. dirty (the probe's -q said so): Apple repairs with -y and, if that
 *      fails, mounts force,rdonly. NextBSD never repairs automatically: an
 *      automatic mount of a dirty volume goes straight to read-only, the
 *      disk keeps kDADiskStateRequireRepair for #199's agent to offer a
 *      repair, and quotas are not repaired either. NTFS always reports
 *      dirty (fsutil cannot read the $Volume flag yet), so NTFS mounts
 *      read-only until it can. A client mount of a dirty volume without
 *      "force" or "ro" fails with DA_EDIRTY, as on Apple.
 *   6. mount point: /Volumes/<DAVolumeName or "Untitled">, then "<name> 1"
 *      to "<name> 99"; '/' becomes ':'; mkdir 0111, chown to the owner.
 *   7. /sbin/mount -t <kind> -o <options> <device> <mountpoint>, as root.
 *      Apple's -k does not exist in NextBSD's mount(8) and is dropped.
 *      Apple runs mount as the disk owner; an unprivileged mount here
 *      would need vfs.usermount (kernel patch 0008, which
 *      nextbsd-kernel#229 wants gone) and device-node access, so root.
 *      Helpers outside /sbin go in as -o mountprog=<FSMountExecutable>.
 *      There is no retry: a failed mount is a failed mount, as on Apple.
 *   8. success: the EVFILT_FS refresh (DAVolume.c, #193) sets DAVolumePath,
 *      which is the "mounted" signal clients (#197) watch.
 *
 * The daemon owns /Volumes: it creates and sweeps the folder at startup,
 * and removes only the mount points it made (gDAMountPointList), once
 * they are no longer mounted on.
 *
 * Before step 1 the /etc/fstab mount map (#196, Apple's gDAMountMapList1
 * scan) is consulted; the first entry, in file order, whose kind filter
 * passes and whose id matches wins:
 *   UUID=    DAVolumeUUID, as on Apple; NextBSD also accepts DAMediaUUID
 *            (the GPT partition UUID), since fsutil's -k reports that UUID
 *            today and a filesystem serial later;
 *   LABEL=   DAVolumeName, exactly (fstab's \040 is a space);
 *   DEVICE=  every key of the XML dictionary equals the disk's description
 *            value (Apple: IOServiceMatchPropertyTable on the IOMedia). Keys
 *            are kDADiskDescription* names; the IOMedia property names
 *            Apple users write (Content, UUID, BSD Name, ...) are accepted
 *            as aliases for the DAMedia* key they stand for.
 * For an automatic mount, "auto" sets _kDADiskStateMountAutomatic and
 * NoDefer on the disk (so it mounts even where the bundle said
 * autodiskmount=false, and before a console user exists) and "noauto"
 * cancels it; a client mount ignores both, as on Apple. The entry's options
 * go after the helper and trust defaults, so mount(8)'s last-wins rule lets
 * a fstab "suid" or "-u=1001" override them (Apple inserts its defaults in
 * front for the same effect). Its mount point is used only when the caller
 * gave none; like Apple, the daemon does not create it, so a missing
 * directory fails the mount. A dirty volume forced read-only also loses a
 * fstab "rw" (NextBSD's never-repair rule; Apple repairs first).
 */
#include "DAMount.h"
#include "DACommand.h"
#include "DAFileSystem.h"
#include "DAStage.h"
#include "DASupport.h"
#include "DAThread.h"
#include "DAVolume.h"

#include <sys/param.h>
#include <sys/queue.h>
#include <sys/mount.h>
#include <sys/stat.h>

#include <dirent.h>
#include <errno.h>
#include <fstab.h>
#include <grp.h>
#include <limits.h>
#include <paths.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef GID_WHEEL
#define GID_WHEEL	0
#endif

/* Apple's DAMain.c kDAMainMountPointFolderCookieFile. */
#define DA_MOUNT_POINT_COOKIE	".autodiskmounted"

/*
 * A FAT volume on a disk that also has a FreeBSD slice (MBR) or a FreeBSD
 * ZFS or UFS partition (GPT): the boot partition of a NextBSD (or
 * FreeBSD) install, not media to show on the desktop. USB sticks and
 * cards carry no such partition, and mount as before.
 */
static int
DAMountIsSystemBootVolume(const struct da_disk *disk, const char *kind)
{
	static const char *systems[] = {
		"FreeBSD",				/* MBR slice, type 165 */
		"516E7CBA-6ECF-11D6-8FF8-00022D09712B",	/* freebsd-zfs */
		"516E7CB6-6ECF-11D6-8FF8-00022D09712B",	/* freebsd-ufs */
	};
	const struct da_disk *sub;
	CFTypeRef content;
	char buf[64];
	unsigned i;

	if (disk->whole == NULL || kind == NULL || strcmp(kind, "msdosfs") != 0)
		return (0);
	TAILQ_FOREACH(sub, &gDADiskList, link) {
		if (sub == disk || sub->whole != disk->whole)
			continue;
		content = DADiskGetDescription(sub,
		    kDADiskDescriptionMediaContentKey);
		if (content == NULL || CFGetTypeID(content) !=
		    CFStringGetTypeID() || !CFStringGetCString(content, buf,
		    sizeof(buf), kCFStringEncodingUTF8))
			continue;
		for (i = 0; i < sizeof(systems) / sizeof(systems[0]); i++)
			if (strcmp(buf, systems[i]) == 0)
				return (1);
	}
	return (0);
}

/* gDAMountPointList: the mount points this daemon made. */
struct da_mount_point {
	TAILQ_ENTRY(da_mount_point)	link;
	char				*path;
	int				 inflight;	/* mount not finished */
};
static TAILQ_HEAD(, da_mount_point) gDAMountPointList =
    TAILQ_HEAD_INITIALIZER(gDAMountPointList);

static dispatch_queue_t	g_queue;

/* --- preferences ---------------------------------------------------------- */

static int
desc_true(const struct da_disk *disk, CFStringRef key)
{
	return (DADiskGetDescription(disk, key) == kCFBooleanTrue);
}

static int
desc_false(const struct da_disk *disk, CFStringRef key)
{
	return (DADiskGetDescription(disk, key) == kCFBooleanFalse);
}

int
DAMountGetPreference(const struct da_disk *disk, DAMountPreference preference)
{
	int removable = desc_true(disk, kDADiskDescriptionMediaRemovableKey);
	int internal = desc_true(disk, kDADiskDescriptionDeviceInternalKey);

	switch (preference) {
	case kDAMountPreferenceDefer:
		if (removable)
			return (DAPreferenceGetBool(
			    kDAPreferenceMountDeferRemovableKey, 1));
		if (internal)
			return (DAPreferenceGetBool(
			    kDAPreferenceMountDeferInternalKey, 0));
		return (DAPreferenceGetBool(
		    kDAPreferenceMountDeferExternalKey, 1));
	case kDAMountPreferenceTrust:
		if (removable)
			return (DAPreferenceGetBool(
			    kDAPreferenceMountTrustRemovableKey, 0));
		if (internal)
			return (DAPreferenceGetBool(
			    kDAPreferenceMountTrustInternalKey, 1));
		return (DAPreferenceGetBool(
		    kDAPreferenceMountTrustExternalKey, 0));
	case kDAMountPreferenceDisableAutoMount:
		return (DAPreferenceGetBool(kDAPreferenceAutoMountDisableKey,
		    0));
	}
	return (0);
}

/* --- gDAMountPointList ---------------------------------------------------- */

static struct da_mount_point *
mount_point_find(const char *path)
{
	struct da_mount_point *mp;

	TAILQ_FOREACH(mp, &gDAMountPointList, link)
		if (strcmp(mp->path, path) == 0)
			return (mp);
	return (NULL);
}

static void
mount_point_add(const char *path)
{
	struct da_mount_point *mp;

	mp = calloc(1, sizeof(*mp));
	if (mp == NULL || (mp->path = strdup(path)) == NULL) {
		free(mp);
		return;
	}
	mp->inflight = 1;
	TAILQ_INSERT_TAIL(&gDAMountPointList, mp, link);
}

/*
 * DAMountRemoveMountPoint: rmdir a mount point this daemon made. rmdir(2)
 * refuses a directory that is mounted on or not empty, so a busy one stays.
 */
static void
mount_point_remove(struct da_mount_point *mp)
{
	if (rmdir(mp->path) != 0 && errno != ENOENT)
		DALog("DA-MOUNT: cannot remove mount point \"%s\": %s",
		    mp->path, strerror(errno));
	else
		DALogDebug("DA-MOUNT: removed mount point \"%s\"", mp->path);
	TAILQ_REMOVE(&gDAMountPointList, mp, link);
	free(mp->path);
	free(mp);
}

void
DAMountPointListRefresh(const char *const *mounted, int count)
{
	struct da_mount_point *mp, *next;
	int i;

	TAILQ_FOREACH_SAFE(mp, &gDAMountPointList, link, next) {
		if (mp->inflight)
			continue;
		for (i = 0; i < count; i++)
			if (strcmp(mounted[i], mp->path) == 0)
				break;
		if (i == count)
			mount_point_remove(mp);
	}
}

void
DAMountRemoveMountPoint(const char *path)
{
	struct da_mount_point *mp;

	if (path == NULL)
		return;
	mp = mount_point_find(path);
	if (mp != NULL && !mp->inflight)
		mount_point_remove(mp);
}

/* --- /Volumes ------------------------------------------------------------- */

void
DAMountPointFolderCreate(void)
{
	struct stat st, est;
	struct dirent *de;
	DIR *d;
	int swept = 0, kept = 0;

	if (access(DA_MOUNT_POINT_FOLDER, F_OK) != 0) {
		if (mkdir(DA_MOUNT_POINT_FOLDER, 0755) != 0) {
			/*
			 * Apple exits with EX_SOFTWARE here. launchd would only
			 * respawn the daemon into the same failure and the disk
			 * model with it, so log and go on; mounts then fail.
			 */
			DALog("DA-VOLUMES: cannot create %s: %s",
			    DA_MOUNT_POINT_FOLDER, strerror(errno));
			return;
		}
		(void)chown(DA_MOUNT_POINT_FOLDER, 0, GID_WHEEL);
		DALog("DA-VOLUMES: created %s (0755 root:wheel)",
		    DA_MOUNT_POINT_FOLDER);
		return;
	}

	(void)chmod(DA_MOUNT_POINT_FOLDER, 0755);
	(void)chown(DA_MOUNT_POINT_FOLDER, (uid_t)-1, GID_WHEEL);
	if (stat(DA_MOUNT_POINT_FOLDER, &st) != 0 ||
	    (d = opendir(DA_MOUNT_POINT_FOLDER)) == NULL) {
		DALog("DA-VOLUMES: cannot read %s: %s", DA_MOUNT_POINT_FOLDER,
		    strerror(errno));
		return;
	}
	while ((de = readdir(d)) != NULL) {
		char path[MAXPATHLEN], file[MAXPATHLEN];

		if (strcmp(de->d_name, ".") == 0 ||
		    strcmp(de->d_name, "..") == 0)
			continue;
		(void)snprintf(path, sizeof(path), "%s/%s",
		    DA_MOUNT_POINT_FOLDER, de->d_name);
		if (lstat(path, &est) != 0)
			continue;
		if (S_ISDIR(est.st_mode)) {
			/*
			 * Apple unlinks its cookie file first. Only in a plain
			 * directory: a different st_dev is a live mount, and a
			 * file of that name on someone's volume is theirs.
			 */
			if (est.st_dev == st.st_dev) {
				(void)snprintf(file, sizeof(file), "%s/%s",
				    path, DA_MOUNT_POINT_COOKIE);
				(void)unlink(file);
			}
			if (rmdir(path) == 0) {
				swept++;
				DALog("DA-VOLUMES: removed stale \"%s\"", path);
			} else
				kept++;
		} else if (S_ISLNK(est.st_mode)) {
			if (unlink(path) == 0) {
				swept++;
				DALog("DA-VOLUMES: removed stale link \"%s\"",
				    path);
			} else
				kept++;
		} else
			kept++;
	}
	(void)closedir(d);
	DALog("DA-VOLUMES: %s is 0%o uid=%u gid=%u, %d stale removed, "
	    "%d in use kept", DA_MOUNT_POINT_FOLDER,
	    (unsigned)(st.st_mode & 07777), (unsigned)st.st_uid,
	    (unsigned)st.st_gid, swept, kept);
}

/*
 * DAMountCreateMountPointWithAction(kDAMountPointActionMake): the first of
 * /Volumes/<name>, "<name> 1" ... "<name> 99" that mkdir(2) creates.
 */
static int
mount_point_create(const struct da_disk *disk, char *path, size_t len)
{
	char name[NAME_MAX + 1];
	size_t max, n;
	char *p;
	int i;

	if (DADiskGetDescriptionCString(disk, kDADiskDescriptionVolumeNameKey,
	    name, sizeof(name)) != 0 || name[0] == '\0')
		(void)strlcpy(name, "Untitled", sizeof(name));

	/*
	 * Apple truncates to MNAMELEN - 20. NextBSD's MNAMELEN is 1024 but a
	 * path component is NAME_MAX, so keep room for " 99" under that, and
	 * cut on a UTF-8 character boundary.
	 */
	max = MNAMELEN - 20;
	if (max > NAME_MAX - 3)
		max = NAME_MAX - 3;
	n = strlen(name);
	if (n > max) {
		n = max;
		while (n > 0 && ((unsigned char)name[n] & 0xc0) == 0x80)
			n--;
		name[n] = '\0';
	}
	while ((p = strchr(name, '/')) != NULL)
		*p = ':';
	if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
		(void)strlcpy(name, "Untitled", sizeof(name));

	for (i = 0; i < 100; i++) {
		if (i == 0)
			(void)snprintf(path, len, "%s/%s",
			    DA_MOUNT_POINT_FOLDER, name);
		else
			(void)snprintf(path, len, "%s/%s %d",
			    DA_MOUNT_POINT_FOLDER, name, i);
		if (mkdir(path, 0111) == 0) {
			if (disk->user_uid != 0)
				(void)chown(path, disk->user_uid, (gid_t)-1);
			mount_point_add(path);
			return (0);
		}
		if (errno != EEXIST)
			break;
	}
	path[0] = '\0';
	return (-1);
}

/* --- already mounted? ----------------------------------------------------- */

/*
 * Pools imported by a mount helper that exports on unmount. The mount is
 * not of the disk (its source is the pool's name), so the record is what
 * ties the mount point to the disk, and the unmount to the export. A record
 * is made before the mount and lives until the pool is known to be exported.
 */
#define DA_POOL_MOUNTS	16
enum da_pool_state {
	DA_POOL_FREE = 0,
	DA_POOL_MOUNTING,	/* mount(8) is running; no pool name yet */
	DA_POOL_MOUNTED,
	DA_POOL_EXPORTING,	/* the helper's -e or -x is running */
	DA_POOL_FAILED,		/* it failed: the pool is still imported */
};
struct da_pool_mount {
	enum da_pool_state	state;
	int	gone;			/* the disk went away: use -x */
	int	forced;			/* the export running is -x */
	int	restage;		/* an automatic mount was refused */
	char	mountpoint[MAXPATHLEN];
	char	id[MAXPATHLEN];		/* the disk it was mounted for */
	char	pool[256];		/* the pool's name, from statfs */
	char	helper[MAXPATHLEN];	/* its export: helper -e POOL MP */
	DAMountPoolCallback	waiter;	/* told when the export is over */
	void	*waiter_context;
};
static struct da_pool_mount g_pool_mounts[DA_POOL_MOUNTS];

/* The mount helper's exit status for a pool that another system used last. */
#define DA_POOL_FOREIGN	77

/*
 * The mount helper's option to import such a pool all the same, read-only. Only
 * DAMountWithArguments adds it, for a client; from anywhere else it is dropped.
 */
#define DA_POOL_FORCE_OPTION	"forceimport"

/* The mount helper's list of the pools it imported (zfs-mount, zfs.fs). */
#define DA_POOL_STATE	"/var/run/diskarbitrationd.zfs"

static struct da_pool_mount *
pool_mount_free_slot(void)
{
	int i;

	for (i = 0; i < DA_POOL_MOUNTS; i++)
		if (g_pool_mounts[i].state == DA_POOL_FREE)
			return (&g_pool_mounts[i]);
	return (NULL);
}

static struct da_pool_mount *
pool_mount_for_disk(const char *id, enum da_pool_state state)
{
	int i;

	for (i = 0; i < DA_POOL_MOUNTS; i++)
		if (g_pool_mounts[i].state == state &&
		    strcmp(g_pool_mounts[i].id, id) == 0)
			return (&g_pool_mounts[i]);
	return (NULL);
}

/*
 * The source of the ZFS mount on `mountpoint`, into `from`; -1 if there is
 * none. From the kernel's list, not statfs(2): that asks the filesystem, and
 * a pool whose disk has gone could hold up the daemon queue.
 */
static int
pool_mount_source(const char *mountpoint, char *from, size_t len)
{
	struct statfs *list;
	int i, n, found = -1;

	n = getmntinfo(&list, MNT_NOWAIT);
	/* The last one is the one on top. */
	for (i = 0; i < n; i++)
		if (strcmp(list[i].f_mntonname, mountpoint) == 0)
			found = i;
	if (found < 0 || strcmp(list[found].f_fstypename, "zfs") != 0)
		return (-1);
	(void)strlcpy(from, list[found].f_mntfromname, len);
	return (0);
}

int
DAMountPoolDisk(const char *mountpoint, const char *source, const char **id)
{
	const struct da_pool_mount *rec;
	int i, pending = 0;

	*id = NULL;
	for (i = 0; i < DA_POOL_MOUNTS; i++) {
		rec = &g_pool_mounts[i];
		if (rec->state == DA_POOL_FREE ||
		    strcmp(rec->mountpoint, mountpoint) != 0)
			continue;
		if (rec->state == DA_POOL_MOUNTING) {
			pending = 1;
			continue;
		}
		if (strcmp(rec->pool, source) != 0)
			continue;
		if (rec->state == DA_POOL_EXPORTING) {
			pending = 1;
			continue;
		}
		/*
		 * Its disk went and the export failed. A disk with that ID
		 * now is another one, or the same one back: not mounted.
		 */
		if (rec->gone) {
			pending = 1;
			continue;
		}
		*id = rec->id;
		return (1);
	}
	return (pending);
}

/*
 * Apple's probe callback checks getmntinfo before the mount stage. Here
 * the mount refresh (DAVolume.c) normally has set DAVolumePath already;
 * this is the last check before running mount(8): any mount whose source
 * is this disk, by name, by one of its aliases (/dev/ufs/ROOTFS) or by
 * device number, means the disk is in use and is not mounted again.
 */
static int
mounted_elsewhere(const struct da_disk *disk, char *on, size_t len)
{
	struct statfs *list;
	struct stat dst, mst;
	const struct da_pool_mount *rec;
	int i, j, n, have_dst;

	have_dst = stat(disk->id, &dst) == 0 && S_ISCHR(dst.st_mode);
	n = getmntinfo(&list, MNT_NOWAIT);
	for (i = 0; i < n; i++) {
		const char *from = list[i].f_mntfromname;
		int match = strcmp(from, disk->id) == 0;

		for (j = 0; !match && j < DA_DISK_LINK_MAX &&
		    disk->device_link[j] != NULL; j++)
			match = strcmp(from, disk->device_link[j]) == 0;
		if (!match && have_dst &&
		    strncmp(from, _PATH_DEV, sizeof(_PATH_DEV) - 1) == 0 &&
		    stat(from, &mst) == 0 && S_ISCHR(mst.st_mode))
			match = mst.st_rdev == dst.st_rdev;
		if (match) {
			(void)strlcpy(on, list[i].f_mntonname, len);
			return (1);
		}
	}
	/* A pool mounted for this disk: its source is the pool's name. */
	rec = pool_mount_for_disk(disk->id, DA_POOL_MOUNTED);
	if (rec != NULL)
		for (i = 0; i < n; i++)
			if (strcmp(list[i].f_mntonname, rec->mountpoint) == 0) {
				(void)strlcpy(on, rec->mountpoint, len);
				return (1);
			}
	return (0);
}

/* --- the /etc/fstab mount map (#196) -------------------------------------- */

/* Apple's DADiskCompareDescription, with a UUID string matching a CFUUID. */
static int
desc_equal(const struct da_disk *disk, CFStringRef key, CFTypeRef value)
{
	CFTypeRef have = DADiskGetDescription(disk, key);
	CFUUIDRef uuid;
	int equal;

	if (have == NULL || value == NULL)
		return (0);
	if (CFEqual(have, value))
		return (1);
	if (CFGetTypeID(have) != CFUUIDGetTypeID() ||
	    CFGetTypeID(value) != CFStringGetTypeID())
		return (0);
	uuid = CFUUIDCreateFromString(kCFAllocatorDefault, (CFStringRef)value);
	if (uuid == NULL)
		return (0);
	equal = CFEqual(have, uuid);
	CFRelease(uuid);
	return (equal);
}

/* IOMedia property names (Apple's DEVICE= matches the IOMedia) -> DA keys. */
static const struct {
	const char	*iomedia;
	CFStringRef	 key;
} device_alias[] = {
	{ "BSD Name",	kDADiskDescriptionMediaBSDNameKey },
	{ "Content",	kDADiskDescriptionMediaContentKey },
	{ "Ejectable",	kDADiskDescriptionMediaEjectableKey },
	{ "Leaf",	kDADiskDescriptionMediaLeafKey },
	{ "Removable",	kDADiskDescriptionMediaRemovableKey },
	{ "Size",	kDADiskDescriptionMediaSizeKey },
	{ "UUID",	kDADiskDescriptionMediaUUIDKey },
	{ "Whole",	kDADiskDescriptionMediaWholeKey },
	{ "Writable",	kDADiskDescriptionMediaWritableKey },
};

struct device_match {
	const struct da_disk	*disk;
	int			 match;
};

static void
device_match_one(const void *key, const void *value, void *context)
{
	struct device_match *m = context;
	CFStringRef k = key;
	size_t i;

	if (!m->match)
		return;
	if (CFGetTypeID(k) != CFStringGetTypeID()) {
		m->match = 0;
		return;
	}
	for (i = 0; i < sizeof(device_alias) / sizeof(device_alias[0]); i++) {
		char name[32];

		if (CFStringGetCString(k, name, sizeof(name),
		    kCFStringEncodingUTF8) &&
		    strcmp(name, device_alias[i].iomedia) == 0) {
			k = device_alias[i].key;
			break;
		}
	}
	m->match = desc_equal(m->disk, k, value);
}

/* IOServiceMatchPropertyTable over the description dictionary. */
static int
device_match(const struct da_disk *disk, CFDictionaryRef table)
{
	struct device_match m = { disk, 1 };

	if (CFDictionaryGetCount(table) == 0)
		return (0);
	CFDictionaryApplyFunction(table, device_match_one, &m);
	return (m.match);
}

/* The gDAMountMapList1 scan of Apple's DAMountWithArguments. */
static CFDictionaryRef
mount_map_find(const struct da_disk *disk, const char *kind)
{
	CFIndex count, index;
	CFStringRef k;

	if (gDAMountMapList1 == NULL)
		return (NULL);
	k = CFStringCreateWithCString(kCFAllocatorDefault, kind,
	    kCFStringEncodingUTF8);
	if (k == NULL)
		return (NULL);
	count = CFArrayGetCount(gDAMountMapList1);
	for (index = 0; index < count; index++) {
		CFDictionaryRef map;
		CFTypeRef id, filter;

		map = CFArrayGetValueAtIndex(gDAMountMapList1, index);
		id = CFDictionaryGetValue(map, kDAMountMapProbeIDKey);
		filter = CFDictionaryGetValue(map, kDAMountMapProbeKindKey);
		if (id == NULL || (filter != NULL && !CFEqual(filter, k)))
			continue;
		if (CFGetTypeID(id) == CFUUIDGetTypeID()) {
			if (desc_equal(disk, kDADiskDescriptionVolumeUUIDKey,
			    id) || desc_equal(disk,
			    kDADiskDescriptionMediaUUIDKey, id))
				break;
		} else if (CFGetTypeID(id) == CFStringGetTypeID()) {
			if (desc_equal(disk, kDADiskDescriptionVolumeNameKey,
			    id))
				break;
		} else if (CFGetTypeID(id) == CFDictionaryGetTypeID()) {
			if (device_match(disk, id))
				break;
		}
	}
	CFRelease(k);
	return (index < count ?
	    CFArrayGetValueAtIndex(gDAMountMapList1, index) : NULL);
}

static void
map_cstring(CFDictionaryRef map, CFStringRef key, char *buf, size_t len)
{
	CFTypeRef v = CFDictionaryGetValue(map, key);

	buf[0] = '\0';
	if (v != NULL && CFGetTypeID(v) == CFStringGetTypeID() &&
	    !CFStringGetCString(v, buf, (CFIndex)len, kCFStringEncodingUTF8))
		buf[0] = '\0';
}

/* Drop every `option` token from a comma-separated list. */
static void
option_remove(char *list, size_t len, const char *option)
{
	char *copy, *s, *w;

	if ((copy = strdup(list)) == NULL)
		return;
	list[0] = '\0';
	s = copy;
	while ((w = strsep(&s, ",")) != NULL)
		if (strcmp(w, option) != 0)
			(void)DAMountOptionAppend(list, len, w);
	free(copy);
}

/* --- the mount ------------------------------------------------------------ */

struct da_mount_context {
	char		*id;
	uint64_t	 serial;
	char		 mountpoint[MAXPATHLEN];
	int		 made;		/* the daemon created mountpoint */
	struct da_pool_mount *pool;	/* FSExportOnUnmount: its record */
	DAMountCallback	 callback;
	void		*context;
};

/* --- pools: export, removal, restart --------------------------------------- */

/* One line of DA_POOL_STATE: guid, pool, mount point, disk. 0 at the end. */
struct da_pool_line {
	char		 buf[2 * MAXPATHLEN + 512];
	const char	*pool;
	const char	*mountpoint;
	const char	*id;
};

static int
pool_state_next(FILE *fp, struct da_pool_line *line)
{
	char *field[4], *s;
	int n;

	while (fgets(line->buf, sizeof(line->buf), fp) != NULL) {
		s = line->buf;
		s[strcspn(s, "\n")] = '\0';
		for (n = 0; n < 4 && (field[n] = strsep(&s, "\t")) != NULL &&
		    field[n][0] != '\0'; n++)
			;
		if (n != 4 || s != NULL || strncmp(field[2],
		    DA_MOUNT_POINT_FOLDER "/",
		    sizeof(DA_MOUNT_POINT_FOLDER "/") - 1) != 0)
			continue;
		line->pool = field[1];
		line->mountpoint = field[2];
		line->id = field[3];
		return (1);
	}
	return (0);
}

/*
 * The pool the helper imported for disk `id` on `mountpoint`, into `pool`;
 * -1 if it has none. Only the daemon's own small file is read.
 */
static int
pool_state_find(const char *mountpoint, const char *id, char *pool, size_t len)
{
	struct da_pool_line line;
	FILE *fp;
	int found = -1;

	fp = fopen(DA_POOL_STATE, "re");
	if (fp == NULL)
		return (-1);
	while (found != 0 && pool_state_next(fp, &line))
		if (strcmp(line.mountpoint, mountpoint) == 0 &&
		    strcmp(line.id, id) == 0) {
			(void)strlcpy(pool, line.pool, len);
			found = 0;
		}
	(void)fclose(fp);
	return (found);
}

static void	pool_export_done(int status, const char *output,
		    void *context);

/*
 * Export the pool of `rec`, off the daemon queue: politely (-e), or when its
 * disk has gone by force (-x), which unmounts it too. The helper refuses a
 * pool it did not import itself. The record waits for the result.
 */
static void
pool_export(struct da_pool_mount *rec, int force)
{
	char *argv[5];

	rec->state = DA_POOL_EXPORTING;
	rec->forced = force;
	argv[0] = rec->helper;
	argv[1] = (char *)(uintptr_t)(force ? "-x" : "-e");
	argv[2] = rec->pool;
	argv[3] = rec->mountpoint;
	argv[4] = NULL;
	DALog("DA-MOUNT: %s: %s pool %s (\"%s\")", rec->id,
	    force ? "force-exporting" : "exporting", rec->pool,
	    rec->mountpoint);
	DACommandExecute(argv, kDACommandExecuteOptionCaptureStderr, g_queue,
	    pool_export_done, rec);
}

/* Tell who waits for the export of `rec`, if anyone does. */
static void
pool_export_tell(struct da_pool_mount *rec, int status)
{
	DAMountPoolCallback waiter = rec->waiter;

	rec->waiter = NULL;
	if (waiter != NULL)
		waiter(status, rec->waiter_context);
}

static void
pool_export_done(int status, const char *output, void *context)
{
	struct da_pool_mount *rec = context;
	struct da_disk *disk;

	if (status != 0) {
		DALog("DA-MOUNT-FAIL: %s: pool %s was NOT exported (status "
		    "%d)%s%s; it is still imported", rec->id, rec->pool,
		    status, output[0] != '\0' ? ": " : "", output);
		if (rec->gone && !rec->forced) {
			/* The disk went while -e ran. */
			pool_export(rec, 1);
			return;
		}
		rec->state = DA_POOL_FAILED;
		rec->restage = 0;
		pool_export_tell(rec, EBUSY);
		return;
	}
	DALog("DA-MOUNT: %s: pool %s exported", rec->id, rec->pool);
	rec->state = DA_POOL_FREE;
	/* -x unmounted it: let the mount point and DAVolumePath go. */
	DAVolumeRefresh();
	/* The disk came back meanwhile and was refused: mount it now. */
	disk = rec->restage ? DADiskListFind(rec->id) : NULL;
	if (disk != NULL && !disk->volume_only && DADiskGetDescription(disk,
	    kDADiskDescriptionVolumePathKey) == NULL) {
		disk->state &= ~kDADiskStateStagedMount;
		DAStageSignal();
	}
	pool_export_tell(rec, 0);
}

/* Export the pool of `rec`, unless that runs already, and tell `callback`. */
static void
pool_export_wait(struct da_pool_mount *rec, DAMountPoolCallback callback,
    void *context)
{
	if (rec->waiter != NULL) {
		/* Requests on a disk run one by one, so never; but never lie. */
		callback(EBUSY, context);
		return;
	}
	rec->waiter = callback;
	rec->waiter_context = context;
	if (rec->state != DA_POOL_EXPORTING)
		pool_export(rec, rec->gone);
}

/*
 * The pool on `path` is unmounted: export it, as its helper was asked to
 * on mount. Called on the daemon queue after a client's successful
 * unmount, whose answer waits for `callback`.
 */
int
DAMountPoolExportAfterUnmount(const char *path, DAMountPoolCallback callback,
    void *context)
{
	struct da_pool_mount *rec = NULL;
	int i;

	/* A failed export may have left an older record for this path. */
	for (i = 0; i < DA_POOL_MOUNTS; i++) {
		if (g_pool_mounts[i].state == DA_POOL_FREE ||
		    g_pool_mounts[i].state == DA_POOL_MOUNTING ||
		    strcmp(g_pool_mounts[i].mountpoint, path) != 0)
			continue;
		if (rec == NULL || g_pool_mounts[i].state == DA_POOL_MOUNTED)
			rec = &g_pool_mounts[i];
	}
	if (rec == NULL)
		return (0);
	pool_export_wait(rec, callback, context);
	return (1);
}

int
DAMountPoolExportForDisk(const char *id, DAMountPoolCallback callback,
    void *context)
{
	struct da_pool_mount *rec;
	int i;

	for (i = 0; i < DA_POOL_MOUNTS; i++) {
		rec = &g_pool_mounts[i];
		/* Of one whose disk went, the disk here now knows nothing. */
		if (rec->state == DA_POOL_FREE ||
		    rec->state == DA_POOL_MOUNTING || rec->gone ||
		    strcmp(rec->id, id) != 0)
			continue;
		pool_export_wait(rec, callback, context);
		return (1);
	}
	return (0);
}

int
DAMountPoolIsMounting(const char *id)
{
	return (pool_mount_for_disk(id, DA_POOL_MOUNTING) != NULL);
}

/* A forced unmount of a mount whose disk has gone: copies, for the worker. */
struct da_gone_mount {
	char	id[MAXPATHLEN];
	char	path[MNAMELEN];
	char	fsid[64];	/* "FSID:a:b": this mount, not its path */
};

/* On a worker thread: it can block on the missing device. */
static int
gone_unmount(void *context)
{
	struct da_gone_mount *gone = context;

	if (unmount(gone->fsid, MNT_FORCE | MNT_BYFSID) == 0)
		return (0);
	return (errno != 0 ? errno : EIO);
}

static void
gone_unmount_done(int status, void *context)
{
	struct da_gone_mount *gone = context;

	if (status != 0)
		DALog("DA-MOUNT: %s: force unmount of \"%s\" failed: %s",
		    gone->id, gone->path, strerror(status));
	else {
		DALog("DA-MOUNT: %s: force-unmounted \"%s\"", gone->id,
		    gone->path);
		DAMountRemoveMountPoint(gone->path);
	}
	free(gone);
}

/*
 * The disk `disk` has gone (DAGeom.c). Its mounts can't be unmounted
 * politely, and a pool imported from it can't be exported: force both, off
 * the daemon queue. Nothing is written to the disk.
 */
void
DAMountDisappeared(const struct da_disk *disk)
{
	struct da_pool_mount *rec;
	struct da_gone_mount *gone;
	struct statfs *list;
	int i, j, n;

	n = getmntinfo(&list, MNT_NOWAIT);
	for (i = 0; i < n; i++) {
		const char *from = list[i].f_mntfromname;
		int match = strcmp(from, disk->id) == 0;

		for (j = 0; !match && j < DA_DISK_LINK_MAX &&
		    disk->device_link[j] != NULL; j++)
			match = strcmp(from, disk->device_link[j]) == 0;
		if (!match)
			continue;
		DALog("DA-MOUNT: %s is gone: force-unmounting \"%s\"",
		    disk->id, list[i].f_mntonname);
		gone = calloc(1, sizeof(*gone));
		if (gone == NULL) {
			DALog("DA-MOUNT: %s: out of memory; \"%s\" stays "
			    "mounted", disk->id, list[i].f_mntonname);
			continue;
		}
		(void)strlcpy(gone->id, disk->id, sizeof(gone->id));
		(void)strlcpy(gone->path, list[i].f_mntonname,
		    sizeof(gone->path));
		(void)snprintf(gone->fsid, sizeof(gone->fsid), "FSID:%d:%d",
		    list[i].f_fsid.val[0], list[i].f_fsid.val[1]);
		DAThreadExecute(gone_unmount, gone, gone_unmount_done, gone);
	}

	/* Pools: the helper's -x unmounts and exports. */
	for (i = 0; i < DA_POOL_MOUNTS; i++) {
		rec = &g_pool_mounts[i];
		if (strcmp(rec->id, disk->id) != 0)
			continue;
		switch (rec->state) {
		case DA_POOL_MOUNTED:
		case DA_POOL_FAILED:
			rec->gone = 1;
			pool_export(rec, 1);
			break;
		case DA_POOL_EXPORTING:
			rec->gone = 1;	/* pool_export_done forces it */
			break;
		case DA_POOL_MOUNTING:	/* mount_done sees the disk gone */
		case DA_POOL_FREE:
			break;
		}
	}
}

/* The mount helper that exports pools at startup (zfs.fs). */
#define DA_POOL_HELPER \
    "/System/Library/Filesystems/zfs.fs/Contents/Resources/zfs-mount"

/*
 * Make the records agree with the helper's file: an earlier run of this
 * daemon mounted pools that are still there, and the sweep exports some.
 */
static void
pool_records_load(void)
{
	struct da_pool_line line;
	struct da_pool_mount *rec;
	char from[MNAMELEN], pool[sizeof(rec->pool)];
	FILE *fp;
	int i;

	for (i = 0; i < DA_POOL_MOUNTS; i++) {
		rec = &g_pool_mounts[i];
		if (rec->state == DA_POOL_MOUNTED &&
		    pool_mount_source(rec->mountpoint, from,
		    sizeof(from)) != 0 && pool_state_find(rec->mountpoint,
		    rec->id, pool, sizeof(pool)) != 0)
			rec->state = DA_POOL_FREE;
	}
	fp = fopen(DA_POOL_STATE, "re");
	if (fp == NULL) {
		if (errno != ENOENT)
			DALog("DA-MOUNT: cannot read %s: %s", DA_POOL_STATE,
			    strerror(errno));
		return;
	}
	while (pool_state_next(fp, &line)) {
		if (pool_mount_source(line.mountpoint, from,
		    sizeof(from)) != 0 || strcmp(from, line.pool) != 0)
			continue;
		for (i = 0; i < DA_POOL_MOUNTS; i++)
			if (g_pool_mounts[i].state != DA_POOL_FREE &&
			    strcmp(g_pool_mounts[i].mountpoint,
			    line.mountpoint) == 0)
				break;
		if (i < DA_POOL_MOUNTS)
			continue;	/* known already */
		rec = pool_mount_free_slot();
		if (rec == NULL) {
			DALog("DA-MOUNT: no room to record pool %s on \"%s\"",
			    line.pool, line.mountpoint);
			break;
		}
		memset(rec, 0, sizeof(*rec));
		(void)strlcpy(rec->mountpoint, line.mountpoint,
		    sizeof(rec->mountpoint));
		(void)strlcpy(rec->id, line.id, sizeof(rec->id));
		(void)strlcpy(rec->pool, line.pool, sizeof(rec->pool));
		(void)strlcpy(rec->helper, DA_POOL_HELPER,
		    sizeof(rec->helper));
		rec->state = DA_POOL_MOUNTED;
		DALog("DA-MOUNT: %s: pool %s is still on \"%s\" from an "
		    "earlier run", rec->id, rec->pool, rec->mountpoint);
	}
	(void)fclose(fp);
}

static void
sweep_done(int status, const char *output, void *context __unused)
{
	if (status != 0)
		DALog("DA-MOUNT: startup sweep of stale pools failed (status "
		    "%d)%s%s", status, output[0] != '\0' ? ": " : "", output);
	else if (output[0] != '\0')
		DALog("DA-MOUNT: startup sweep: %s", output);
	pool_records_load();
	DAVolumeRefresh();
}

/* On the daemon queue. */
static void
sweep_start(void *context __unused)
{
	char *argv[3];

	/*
	 * Before the sweep too: the first walk does not wait for it, and must
	 * not take a pool that is still mounted for a disk of its own.
	 */
	pool_records_load();
	argv[0] = (char *)(uintptr_t)DA_POOL_HELPER;
	argv[1] = (char *)(uintptr_t)"-s";
	argv[2] = NULL;
	DACommandExecute(argv, kDACommandExecuteOptionCaptureStderr, g_queue,
	    sweep_done, NULL);
}

void
DAMountSweepStalePools(void)
{
	if (access(DA_POOL_HELPER, X_OK) != 0)
		return;
	dispatch_sync_f(g_queue, NULL, sweep_start);
}

/*
 * The mount helper of `rec` is done, with `status`. Returns the status of the
 * mount: 0 only if the pool's root dataset really is on the mount point and
 * the disk is still there. Otherwise the pool is on its way out again.
 * `present` is the disk's being there; `replaced`, as another disk object.
 */
static int
pool_mount_done(struct da_pool_mount *rec, int status, int present,
    int replaced)
{
	char from[MNAMELEN];
	int mounted;

	from[0] = '\0';
	mounted = status == 0 && pool_mount_source(rec->mountpoint, from,
	    sizeof(from)) == 0 && from[0] != '\0' && strchr(from, '/') == NULL;
	if (mounted && present) {
		(void)strlcpy(rec->pool, from, sizeof(rec->pool));
		rec->state = DA_POOL_MOUNTED;
		return (0);
	}
	rec->gone = !present;
	rec->restage = replaced;
	/* What the helper imported is in its file, mounted or not. */
	if (pool_state_find(rec->mountpoint, rec->id, rec->pool,
	    sizeof(rec->pool)) != 0) {
		if (from[0] == '\0') {
			rec->state = DA_POOL_FREE;
			return (status != 0 ? status : EIO);
		}
		(void)strlcpy(rec->pool, from, sizeof(rec->pool));
		rec->pool[strcspn(rec->pool, "/")] = '\0';
	}
	if (status != 0)
		DALog("DA-MOUNT: %s: the failed mount left pool %s imported",
		    rec->id, rec->pool);
	else if (!mounted)
		DALog("DA-MOUNT: %s: \"%s\" is not the root dataset of a pool "
		    "(source \"%s\")", rec->id, rec->mountpoint, from);
	else
		DALog("DA-MOUNT: %s went away while its pool %s was mounted",
		    rec->id, rec->pool);
	pool_export(rec, rec->gone);
	return (status != 0 ? status : present ? EIO : ENXIO);
}

static void
mount_finish(struct da_mount_context *ctx, int status)
{
	if (ctx->callback != NULL)
		ctx->callback(status, status == 0 ? ctx->mountpoint : NULL,
		    ctx->context);
	free(ctx->id);
	free(ctx);
}

/* __DAMountWithArgumentsCallbackStage2, on the daemon queue. */
static void
mount_done(int status, const char *output, void *context)
{
	struct da_mount_context *ctx = context;
	struct da_mount_point *mp;
	struct da_disk *disk;
	int replaced = 0, pool_status = 0;

	disk = DADiskListFind(ctx->id);
	if (disk != NULL && disk->serial != ctx->serial) {
		replaced = 1;
		disk = NULL;
	}
	if (disk != NULL)
		disk->state &= ~kDADiskStateMountOngoing;
	if (ctx->pool != NULL)
		pool_status = pool_mount_done(ctx->pool, status, disk != NULL,
		    replaced);

	if (ctx->pool != NULL) {
		/* Before the disk appears, so that its appearance says why. */
		if (disk != NULL)
			DADiskSetDescriptionString(disk,
			    kDADiskDescriptionVolumeMountRefusalKey,
			    status == DA_POOL_FOREIGN ?
			    kDAVolumeMountRefusalForeign :
			    status != 0 || pool_status != 0 ?
			    kDAVolumeMountRefusalUnhealthy : NULL);
		/* An eject may wait for this (DARequest.c). */
		DAStageSignal();
	}

	mp = ctx->made ? mount_point_find(ctx->mountpoint) : NULL;
	if (status != 0) {
		DALog("DA-MOUNT: %s mount on \"%s\" failed (status %d)%s%s",
		    ctx->id, ctx->mountpoint, status,
		    output[0] != '\0' ? ": " : "", output);
		if (mp != NULL)
			mount_point_remove(mp);
		mount_finish(ctx, status == DA_COMMAND_NOT_RUN ? ENOEXEC :
		    (status > 0 ? EIO : status));
		return;
	}
	if (mp != NULL)
		mp->inflight = 0;
	if (pool_status != 0) {
		/* Its export takes the mount and the mount point away. */
		mount_finish(ctx, pool_status);
		return;
	}
	DALog("DA-MOUNT: %s mounted on \"%s\"", ctx->id, ctx->mountpoint);
	/*
	 * The kernel's VQ_MOUNT reaches DAVolume.c too; refreshing here makes
	 * DAVolumePath appear before the caller's callback runs.
	 */
	DAVolumeRefresh();
	mount_finish(ctx, 0);
}

static void
volume_refresh(void *ctx __unused)
{
	DAVolumeRefresh();
}

void
DAMountWithArguments(struct da_disk *disk, const char *mountpoint,
    int automatic, const char *options, DAMountCallback callback,
    void *context)
{
	const struct da_probe_candidate *fs = disk->filesystem;
	struct da_mount_args args;
	struct da_mount_context *ctx = NULL;
	struct da_pool_mount *rec, *pool = NULL;
	struct xvfsconf vfc;
	char on[MNAMELEN], prog[MAXPATHLEN + 16], mountprog[MAXPATHLEN];
	char user[sizeof(args.options)], mapopt[sizeof(args.options)];
	char mappath[MAXPATHLEN], spec[1024];
	CFDictionaryRef map;
	CFTypeRef mapauto = NULL;
	const char *vfs;
	int status = 0, force = 0, forceimport, trusted, decided;
	uid_t uid;
	gid_t gid;

	memset(&args, 0, sizeof(args));

	/* Apple's request layer: nothing to mount, or mounted already. */
	if (fs == NULL || !desc_true(disk,
	    kDADiskDescriptionVolumeMountableKey)) {
		status = ENOTSUP;
		goto out;
	}
	if (DADiskGetDescription(disk, kDADiskDescriptionVolumePathKey) !=
	    NULL || (disk->state & kDADiskStateMountOngoing) != 0) {
		status = EBUSY;
		goto out;
	}

	/* A pool from this disk that is coming or going: not now. */
	if ((rec = pool_mount_for_disk(disk->id, DA_POOL_EXPORTING)) == NULL)
		rec = pool_mount_for_disk(disk->id, DA_POOL_MOUNTING);
	if (rec == NULL && fs->export_on_unmount) {
		char from[MNAMELEN];

		/*
		 * One left imported, by a failed export or by an unmount this
		 * daemon did not make: its helper would refuse the pool's
		 * name, so export it first.
		 */
		rec = pool_mount_for_disk(disk->id, DA_POOL_FAILED);
		if (rec == NULL && (rec = pool_mount_for_disk(disk->id,
		    DA_POOL_MOUNTED)) != NULL && pool_mount_source(
		    rec->mountpoint, from, sizeof(from)) == 0)
			rec = NULL;	/* mounted: mounted_elsewhere's */
		if (rec != NULL)
			pool_export(rec, rec->gone);
	}
	if (rec != NULL) {
		DALog("DA-MOUNT: %s not mounted: pool %s from it is still "
		    "being %s", disk->id, rec->pool[0] != '\0' ? rec->pool :
		    "-", rec->state == DA_POOL_MOUNTING ? "mounted" :
		    "exported");
		if (automatic)
			rec->restage = 1;
		status = EBUSY;
		goto out;
	}

	/*
	 * Caller's options; "force" is Apple's argument, not mount's. They
	 * go after the helper and trust defaults below, as on Apple.
	 */
	user[0] = '\0';
	if (options != NULL) {
		char *copy = strdup(options), *s = copy, *w;

		while (copy != NULL && (w = strsep(&s, ",")) != NULL) {
			if (strcmp(w, "force") == 0)
				force = 1;
			else
				(void)DAMountOptionAppend(user, sizeof(user),
				    w);
		}
		free(copy);
	}

	/*
	 * A pool that another system used last is opened only if a client asks
	 * for both: by force, and read-only. Never automatically.
	 */
	forceimport = !automatic && force && fs->export_on_unmount &&
	    DAMountOptionContains(user, "ro");

	/* The /etc/fstab mount map (Apple's gDAMountMapList1 scan). */
	map = mount_map_find(disk, fs->kind);
	if (map != NULL) {
		/* A volume /etc/fstab names is the admin's, not the user's. */
		disk->state |= kDADiskStateMountSystem;
		map_cstring(map, kDAMountMapSpecKey, spec, sizeof(spec));
		map_cstring(map, kDAMountMapMountOptionsKey, mapopt,
		    sizeof(mapopt));
		map_cstring(map, kDAMountMapMountPathKey, mappath,
		    sizeof(mappath));
		if (automatic) {
			mapauto = CFDictionaryGetValue(map,
			    kDAMountMapMountAutomaticKey);
			if (mapauto == kCFBooleanTrue)
				disk->state |= _kDADiskStateMountAutomatic |
				    _kDADiskStateMountAutomaticNoDefer;
		}
		/* Apple inserts the map's options in front of the caller's. */
		if (mapopt[0] != '\0')
			(void)DAMountOptionPrepend(user, sizeof(user), mapopt);
		if (mountpoint == NULL && mappath[0] != '\0')
			mountpoint = mappath;
		DALog("DA-FSTAB: %s matches %s entry %s%s%s%s%s", disk->id,
		    _PATH_FSTAB, spec, mapauto == kCFBooleanTrue ? ", auto" :
		    mapauto == kCFBooleanFalse ? ", noauto" : "",
		    mapopt[0] != '\0' ? ", options " : "", mapopt,
		    mountpoint == mappath ? ", mount point from fstab" : "");
	}
	/* Not from a client's options or /etc/fstab: see forceimport. */
	if (fs->export_on_unmount)
		option_remove(user, sizeof(user), DA_POOL_FORCE_OPTION);

	/* 1-2: may this mount happen automatically now? */
	if (automatic && DAMountIsSystemBootVolume(disk, fs->kind)) {
		DALog("DA-MOUNT: %s not mounted automatically: the boot "
		    "partition of a disk NextBSD is on", disk->id);
		status = ECANCELED;
		goto out;
	}
	if (automatic) {
		if (mapauto == kCFBooleanFalse) {
			DALog("DA-MOUNT: %s not mounted automatically: %s says "
			    "noauto", disk->id, _PATH_FSTAB);
			status = ECANCELED;
			goto out;
		}
		decided = -1;
		if ((disk->state & _kDADiskStateMountAutomatic) == 0)
			decided = 0;
		else if (disk->state & _kDADiskStateMountAutomaticNoDefer)
			decided = 1;
		if (decided == 0) {
			DALog("DA-MOUNT: %s not mounted automatically: the %s "
			    "entry says autodiskmount=false", disk->id,
			    strrchr(fs->bundle, '/') + 1);
			status = ECANCELED;
			goto out;
		}
		if (decided < 0 && DAMountGetPreference(disk,
		    kDAMountPreferenceDefer) &&
		    !DAConsoleUserGet(&uid, &gid)) {
			DALog("DA-MOUNT: %s: no console users yet, delaying "
			    "mount", disk->id);
			status = ECANCELED;
			goto out;
		}
	}
	/*
	 * The owner (#199): the console user on media they may own
	 * (removable or external, no system mount on the disk), else root.
	 */
	if (!DAConsoleUserGet(&uid, &gid) || !DAConsoleUserMayOwn(disk)) {
		uid = 0;
		gid = 0;
	}
	disk->user_uid = uid;
	disk->user_gid = gid;

	/* The helper must exist; FUSE ports and some kernels lack theirs. */
	vfs = fs->user_impl ? "fusefs" : fs->kind;
	if (getvfsbyname(vfs, &vfc) != 0) {
		DALog("DA-MOUNT: %s kind=%s not mounted: this kernel has no "
		    "%s filesystem", disk->id, fs->kind, vfs);
		status = EOPNOTSUPP;
		goto out;
	}
	mountprog[0] = '\0';
	if (fs->mount_exec != NULL) {
		if (access(fs->mount_exec, X_OK) != 0) {
			DALog("DA-MOUNT: %s kind=%s not mounted: %s is not "
			    "installed", disk->id, fs->kind, fs->mount_exec);
			status = ENOENT;
			goto out;
		}
		(void)snprintf(prog, sizeof(prog), "/sbin/mount_%s", fs->kind);
		if (strcmp(fs->mount_exec, "/sbin/mount") != 0 &&
		    strcmp(fs->mount_exec, prog) != 0)
			(void)strlcpy(mountprog, fs->mount_exec,
			    sizeof(mountprog));
	}

	/*
	 * 3-4: read-only media, trust, filesystem options; then the fstab
	 * map's and the caller's, which win under mount(8)'s last-wins rule.
	 */
	DAMountHelperOptions(fs->kind, disk->user_uid, disk->user_gid, &args);
	(void)DAMountOptionAppend(args.options, sizeof(args.options), user);
	trusted = DAMountGetPreference(disk, kDAMountPreferenceTrust);
	if (!trusted) {
		if (DAPreferenceGetBool(kDAPreferenceMountNoExecuteUntrustedKey,
		    0))
			(void)DAMountOptionPrepend(args.options,
			    sizeof(args.options), "noexec");
		if (args.noatime && DAPreferenceGetBool(
		    kDAPreferenceMountNoAccessTimeUntrustedKey, 1))
			(void)DAMountOptionPrepend(args.options,
			    sizeof(args.options), "noatime");
		(void)DAMountOptionPrepend(args.options, sizeof(args.options),
		    "nosuid");
	}
	if (desc_false(disk, kDADiskDescriptionMediaWritableKey) ||
	    args.readonly)
		(void)DAMountOptionPrepend(args.options, sizeof(args.options),
		    "ro");

	/* 5: dirty volumes are never repaired automatically. */
	if (disk->state & kDADiskStateRequireRepair) {
		if (!DAMountOptionContains(args.options, "ro")) {
			if (!automatic && !force) {
				status = DA_EDIRTY;
				goto out;
			}
			(void)DAMountOptionPrepend(args.options,
			    sizeof(args.options), "ro");
		}
		/* A fstab or caller "rw" after it would undo the "ro". */
		option_remove(args.options, sizeof(args.options), "rw");
		DALog("DA-MOUNT: %s RequireRepair: the volume is dirty and is "
		    "not repaired automatically; mounting it read-only",
		    disk->id);
	}
	if (mountprog[0] != '\0') {
		char opt[MAXPATHLEN + 16];

		if (forceimport) {
			DALog("DA-MOUNT: %s: a client asked to open the pool "
			    "read-only even if another system used it last",
			    disk->id);
			(void)DAMountOptionPrepend(args.options,
			    sizeof(args.options), DA_POOL_FORCE_OPTION);
		}
		(void)snprintf(opt, sizeof(opt), "mountprog=%s", mountprog);
		(void)DAMountOptionPrepend(args.options, sizeof(args.options),
		    opt);
	}

	/* Last check before touching anything: is it in use already? */
	if (mounted_elsewhere(disk, on, sizeof(on))) {
		DALog("DA-MOUNT: %s is already mounted on \"%s\"; not mounting "
		    "it again", disk->id, on);
		/*
		 * Let the mount refresh adopt it, after this dispatch: the
		 * stage machine is walking the disk list right now.
		 */
		dispatch_async_f(g_queue, NULL, volume_refresh);
		status = EBUSY;
		goto out;
	}

	if (fs->export_on_unmount && fs->mount_exec != NULL &&
	    (pool = pool_mount_free_slot()) == NULL) {
		DALog("DA-MOUNT: %s not mounted: %d pools are mounted already",
		    disk->id, DA_POOL_MOUNTS);
		status = ENOSPC;
		goto out;
	}

	ctx = calloc(1, sizeof(*ctx));
	if (ctx == NULL || (ctx->id = strdup(disk->id)) == NULL) {
		free(ctx);
		ctx = NULL;
		status = ENOMEM;
		goto out;
	}
	ctx->serial = disk->serial;
	ctx->callback = callback;
	ctx->context = context;

	/* 6: the mount point. */
	if (mountpoint != NULL && pool != NULL) {
		/*
		 * mount(8) resolves the path before its helper sees it, and
		 * the helper's file and the kernel's list have it that way.
		 * The record must too, or the pool would be lost track of.
		 */
		if (realpath(mountpoint, ctx->mountpoint) == NULL)
			status = errno != 0 ? errno : ENOENT;
		else if (strncmp(ctx->mountpoint, DA_MOUNT_POINT_FOLDER "/",
		    sizeof(DA_MOUNT_POINT_FOLDER "/") - 1) != 0)
			status = EINVAL;
		if (status != 0) {
			DALog("DA-MOUNT: %s not mounted: a pool goes under %s, "
			    "not on \"%s\" (%s)", disk->id,
			    DA_MOUNT_POINT_FOLDER, mountpoint,
			    strerror(status));
			free(ctx->id);
			free(ctx);
			ctx = NULL;
			goto out;
		}
	} else if (mountpoint != NULL)
		(void)strlcpy(ctx->mountpoint, mountpoint,
		    sizeof(ctx->mountpoint));
	else if (mount_point_create(disk, ctx->mountpoint,
	    sizeof(ctx->mountpoint)) == 0)
		ctx->made = 1;
	else {
		DALog("DA-MOUNT: %s: no free mount point under %s: %s",
		    disk->id, DA_MOUNT_POINT_FOLDER, strerror(errno));
		free(ctx->id);
		free(ctx);
		ctx = NULL;
		status = ENOSPC;
		goto out;
	}

	if (pool != NULL) {
		/* Now, so that the refresh its mount sets off knows of it. */
		memset(pool, 0, sizeof(*pool));
		pool->state = DA_POOL_MOUNTING;
		(void)strlcpy(pool->mountpoint, ctx->mountpoint,
		    sizeof(pool->mountpoint));
		(void)strlcpy(pool->id, ctx->id, sizeof(pool->id));
		(void)strlcpy(pool->helper, fs->mount_exec,
		    sizeof(pool->helper));
		ctx->pool = pool;
	}

	/* 7: mount(8). */
	DALog("DA-MOUNT: %s kind=%s on \"%s\" options=%s trusted=%d owner=%u:%u%s",
	    disk->id, fs->kind, ctx->mountpoint,
	    args.options[0] != '\0' ? args.options : "-", trusted,
	    (unsigned)disk->user_uid, (unsigned)disk->user_gid,
	    !trusted && DAMountOptionContains(args.options, "noatime") ?
	    " (noatime: NextBSD default for untrusted media)" : "");
	disk->state |= kDADiskStateMountOngoing;
	{
		char *argv[9];
		int n = 0;

		argv[n++] = "/sbin/mount";
		argv[n++] = "-t";
		argv[n++] = fs->kind;
		if (args.options[0] != '\0') {
			argv[n++] = "-o";
			argv[n++] = args.options;
		}
		argv[n++] = disk->id;
		argv[n++] = ctx->mountpoint;
		argv[n] = NULL;
		DACommandExecute(argv, kDACommandExecuteOptionCaptureStderr,
		    g_queue, mount_done, ctx);
	}
	return;

out:
	if (status != 0 && status != ECANCELED)
		DALogDebug("DA-MOUNT: %s not mounted (status %d)", disk->id,
		    status);
	/* Busy is not the pool's fault; a client's mistake is not either. */
	if (automatic && status != 0 && status != ECANCELED &&
	    status != EBUSY && fs != NULL && fs->export_on_unmount)
		DADiskSetDescriptionString(disk,
		    kDADiskDescriptionVolumeMountRefusalKey,
		    kDAVolumeMountRefusalUnhealthy);
	if (callback != NULL)
		callback(status, NULL, context);
}

void
DAMountInit(dispatch_queue_t queue)
{
	g_queue = queue;
}
