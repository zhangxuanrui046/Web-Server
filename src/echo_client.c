// echo_client.c
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>

int main(int argc, char *argv[])
{
    if (argc != 3) {
        fprintf(stderr, "Usage: %s <ip> <port>\n", argv[0]);
        exit(1);
    }

    int sock = socket(AF_INET, SOCK_STREAM, 0);

    struct sockaddr_in server;
    server.sin_family = AF_INET;
    server.sin_port = htons(atoi(argv[2]));
    inet_pton(AF_INET, argv[1], &server.sin_addr);

    if (connect(sock, (struct sockaddr *)&server, sizeof(server)) < 0) {
        perror("connect");
        exit(1);
    }

    fprintf(stderr, "Connected.\n");

    char buf[8192];

    // --- 关键修复：持续读取 stdin 直到 EOF ---
    while (1) {
        size_t n = fread(buf, 1, sizeof(buf), stdin);
        if (n > 0) {
            send(sock, buf, n, 0);
        }
        if (n < sizeof(buf)) {
            // EOF 或错误
            shutdown(sock, SHUT_WR);  // 告诉服务器不再发送，但继续接收
            break;
        }
    }

    // 接受服务器所有响应
    while (1) {
        ssize_t n = recv(sock, buf, sizeof(buf)-1, 0);
        if (n <= 0) break;
        buf[n] = 0;
        printf("%s", buf);
    }

    close(sock);
    return 0;
}
