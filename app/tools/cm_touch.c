/* cm_touch.c - test helper: send page touch messages to /run/openmpc-page/input.sock.
 * Usage: cm_touch "down 800 320" ["up 800 320"] ...  (each argument is one datagram) */
#include <stdio.h>
#include <stddef.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: %s \"message\" ...\n", argv[0]); return 1; }
    int s = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (s < 0) { perror("socket"); return 1; }
    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    snprintf(a.sun_path, sizeof a.sun_path, "/run/openmpc-page/input.sock");
    socklen_t alen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + strlen(a.sun_path) + 1);
    for (int i = 1; i < argc; i++) {
        if (sendto(s, argv[i], strlen(argv[i]), 0, (struct sockaddr *)&a, alen) < 0) perror("sendto");
    }
    close(s);
    return 0;
}
