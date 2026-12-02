/*
 * Offline prototype. A future boot integration must invoke this before OA.
 * The experimental launcher is responsible for firmware integrity and ordering.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

static void run_loader(const char *path)
{
	char *const args[] = {(char *)path, NULL};

	execv(path, args);
	fprintf(stderr, "mbo boot guard: cannot execute %s: %s\n", path, strerror(errno));
}

int main(int argc, char **argv)
{
	struct stat st, mount_st, device_st;
	int mount_dir = -1, dir = -1, lock = -1, marker = -1, safe = 0, boot;

	boot = argc > 1 && !strcmp(argv[1], "boot");
	if ((!boot && (argc != 5 || strcmp(argv[1], "disarm"))) ||
	    (boot && (argc != 7 || argv[5][0] != '/' || argv[6][0] != '/'))) {
		fprintf(stderr, "usage: mbo_boot_guard boot MOUNT DEVICE STATE_NAME STOCK EXPERIMENT\n"
				"       mbo_boot_guard disarm MOUNT DEVICE STATE_NAME\n");
		return 2;
	}
	if (argv[2][0] != '/' || argv[3][0] != '/' || !argv[4][0] ||
	    strchr(argv[4], '/') || !strcmp(argv[4], ".") || !strcmp(argv[4], ".."))
		goto stock;

	mount_dir = open(argv[2], O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	if (mount_dir < 0 || fstat(mount_dir, &mount_st) ||
	    mount_st.st_uid != geteuid() || (mount_st.st_mode & 0022) ||
	    stat(argv[3], &device_st) || !S_ISBLK(device_st.st_mode) ||
	    mount_st.st_dev != device_st.st_rdev)
		goto stock;
	dir = openat(mount_dir, argv[4], O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	if (dir < 0 || fstat(dir, &st) || !S_ISDIR(st.st_mode) ||
	    st.st_uid != geteuid() || (st.st_mode & 0022) ||
	    st.st_dev != mount_st.st_dev)
		goto stock;

	lock = openat(dir, "guard_lock", O_RDWR | O_NOFOLLOW | O_CLOEXEC);
	if (lock < 0 || fstat(lock, &st) || !S_ISREG(st.st_mode) ||
	    st.st_uid != geteuid() || st.st_nlink != 1 || (st.st_mode & 0022))
		goto stock;
	if (flock(lock, LOCK_EX | LOCK_NB)) {
		close(lock);
		close(dir);
		close(mount_dir);
		return 1;
	}

	if (!boot) {
		/* Persist request removal before the marker can be removed. */
		if ((unlinkat(dir, "request", 0) && errno != ENOENT) || fsync(dir) ||
		    (unlinkat(dir, "in_progress", 0) && errno != ENOENT) || fsync(dir))
			goto stock;
		close(dir);
		close(mount_dir);
		close(lock);
		return 0;
	}

	/* Any marker, including a symlink or directory, disables the experiment. */
	if (fstatat(dir, "in_progress", &st, AT_SYMLINK_NOFOLLOW) == 0 || errno != ENOENT)
		goto stock;
	if (fstatat(dir, "request", &st, AT_SYMLINK_NOFOLLOW) ||
	    !S_ISREG(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 0022))
		goto stock;

	marker = openat(dir, "in_progress",
			O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (marker < 0)
		goto stock;
	if (fsync(marker) == 0 && fsync(dir) == 0)
		safe = 1;
	if (close(marker) != 0)
		safe = 0;
	marker = -1;
	if (safe) {
		close(dir);
		close(mount_dir);
		run_loader(argv[6]);
		/* execv failed before the experimental loader could run. */
		dir = mount_dir = -1;
	}

stock:
	if (marker >= 0)
		close(marker);
	if (lock >= 0)
		close(lock);
	if (dir >= 0)
		close(dir);
	if (mount_dir >= 0)
		close(mount_dir);
	if (boot)
		run_loader(argv[5]);
	return 1;
}
