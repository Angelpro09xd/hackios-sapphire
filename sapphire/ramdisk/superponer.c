/* superponer FROM TO [FROM TO ...]: each directory FROM shown over TO, whose own entries stay (bindfs, union) */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/param.h>
int main(int argc, char **argv)
{
	int bad = 0;
	for (int i = 1; i + 1 < argc; i += 2) {
		struct statfs s;
		if (statfs(argv[i + 1], &s) == 0 && strcmp(s.f_mntonname, argv[i + 1]) == 0) {
			printf("%s: already\n", argv[i + 1]);
			continue;
		}
		if (mount("bindfs", argv[i + 1], MNT_RDONLY | MNT_UNION, argv[i]) != 0) {
			printf("%s on %s: %s\n", argv[i], argv[i + 1], strerror(errno));
			bad = 1;
		} else {
			printf("%s on %s\n", argv[i], argv[i + 1]);
		}
	}
	return bad;
}
