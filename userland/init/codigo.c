/*
 * codigo: the passcode's state (iokit/Kernel/PasscodeState.cpp) on the data volume. "codigo load" puts it back, before launchd starts;
 * "codigo watch" writes it after each change. No file, or a torn one: no passcode, and the phone starts all the same.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>

#define FILE_AT "/private/var/keybags/darwin-codigo.bag"
#define FILE_NEW FILE_AT ".new"
#define BAG "kern.darwin.passcode_bag"

static int save(void)
{
	uint8_t bag[104];
	size_t n = sizeof(bag);
	int fd, ok;

	if (sysctlbyname(BAG, bag, &n, NULL, 0) != 0 || n != sizeof(bag)) {
		printf("codigo: %s: %s\n", BAG, strerror(errno));
		return 0;
	}
	unlink(FILE_NEW);
	if ((fd = open(FILE_NEW, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600)) < 0) {
		printf("codigo: %s: %s\n", FILE_NEW, strerror(errno));
		return 0;
	}
	ok = write(fd, bag, n) == (ssize_t)n && fsync(fd) == 0;
	close(fd);
	memset_s(bag, sizeof(bag), 0, sizeof(bag));
	if (!ok || rename(FILE_NEW, FILE_AT) != 0) {
		printf("codigo: not saved: %s\n", strerror(errno));
		return 0;
	}
	sync();
	return 1;
}

int main(int argc, char **argv)
{
	uint32_t seen = 0;
	uint8_t bag[104];
	int fd;

	if (argc == 2 && strcmp(argv[1], "load") == 0) {
		ssize_t n;

		if ((fd = open(FILE_AT, O_RDONLY | O_NOFOLLOW)) < 0) {
			printf("codigo: no passcode kept (%s)\n", strerror(errno));
			return 0;
		}
		n = read(fd, bag, sizeof(bag));
		close(fd);
		if (n != sizeof(bag) || sysctlbyname(BAG, NULL, NULL, bag, sizeof(bag)) != 0) {
			printf("codigo: what is kept was not taken: %s\n", n == sizeof(bag) ? strerror(errno) : "torn");
		}
		memset_s(bag, sizeof(bag), 0, sizeof(bag));
		return 0;
	}
	if (argc != 2 || strcmp(argv[1], "watch") != 0) {
		printf("usage: codigo load | watch\n");
		return 2;
	}
	/* (the count starts at 0 with the kernel: whatever changed before this ran is written at once) */
	for (;;) {
		uint32_t now = seen;
		size_t n = sizeof(now);

		if (sysctlbyname("kern.darwin.passcode_wait", &now, &n, &seen, sizeof(seen)) != 0) {
			if (errno != EINTR) {
				printf("codigo: passcode_wait: %s\n", strerror(errno));
				sleep(5);
			}
			continue;
		}
		if (save()) {
			seen = now;
		} else {
			sleep(2);
		}
	}
}
