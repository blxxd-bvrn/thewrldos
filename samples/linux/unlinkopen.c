/* An unlinked file must remain usable until its last descriptor and mapping close. */
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/mman.h>

int main(void) {
    const char *path = "/var/tmp/wrld-open-unlink.bin";
    unsigned char block[8192];
    for (unsigned i = 0; i < sizeof block; i++) block[i] = (unsigned char)(i * 37u);
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) { perror("open"); return 1; }
    if (unlink(path) != 0) { perror("unlink"); return 1; }
    unsigned char *map = mmap(NULL, sizeof block, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) { perror("mmap"); return 1; }
    if (write(fd, block, sizeof block) != (ssize_t)sizeof block) { perror("write after unlink"); return 1; }
    if (memcmp(map, block, sizeof block) != 0) { fprintf(stderr, "mapped data differs after write\n"); return 1; }
    map[123] ^= 0xff;
    if (msync(map, sizeof block, MS_SYNC) != 0) { perror("msync"); return 1; }
    if (close(fd) != 0) { perror("close"); return 1; }
    if (munmap(map, sizeof block) != 0) { perror("munmap"); return 1; }
    if (open(path, O_RDONLY) >= 0) { fprintf(stderr, "unlinked path still exists\n"); return 1; }
    puts("open-unlink: writes and shared mappings remain valid until the last reference closes");
    return 0;
}
