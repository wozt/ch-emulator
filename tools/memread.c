#include <stdio.h>
#include <stdlib.h>
#include <fcntl.h>
#include <unistd.h>
/* memread <pid> <hexaddr> <len> : raw memory dump to stdout */
int main(int argc, char **argv) {
    char path[64];
    unsigned long addr = strtoul(argv[2], NULL, 16);
    long len = strtol(argv[3], NULL, 0);
    snprintf(path, sizeof(path), "/proc/%s/mem", argv[1]);
    int fd = open(path, O_RDONLY);
    if (fd < 0) { perror("open"); return 1; }
    if (lseek(fd, (off_t)addr, SEEK_SET) < 0) { perror("lseek"); return 1; }
    unsigned char buf[4096];
    long done = 0;
    while (done < len) {
        long chunk = len - done > 4096 ? 4096 : len - done;
        ssize_t n = read(fd, buf, chunk);
        if (n <= 0) { perror("read"); return 1; }
        fwrite(buf, 1, n, stdout);
        done += n;
    }
    return 0;
}
