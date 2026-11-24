#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <winsock.h>

#ifndef SD_SEND
#define SD_SEND 1
#endif

int main(int argc, char** argv) {
    WSADATA data;
    SOCKET socket_value;
    struct sockaddr_in address;
    char buffer[262144];
    unsigned long start;
    unsigned long end;
    unsigned long remaining = 4UL * 1024UL * 1024UL;
    int requested_send_buffer = 0;
    int nodelay = 1;
    int actual_send_buffer = 0;
    int option_length = sizeof(actual_send_buffer);
    if (argc < 3 || argc > 5)
        return 2;
    if (argc == 4)
        requested_send_buffer = atoi(argv[3]);
    if (argc == 5) {
        requested_send_buffer = atoi(argv[3]);
        nodelay = atoi(argv[4]);
    }
    if (WSAStartup(MAKEWORD(1, 1), &data) != 0)
        return 3;
    socket_value = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (socket_value == INVALID_SOCKET)
        return 4;
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = inet_addr(argv[1]);
    address.sin_port = htons((u_short)atoi(argv[2]));
    if (connect(socket_value, (struct sockaddr*)&address, sizeof(address)) != 0) {
        printf("connect=%d\n", WSAGetLastError());
        return 5;
    }
    {
        int enabled = nodelay;
        if (setsockopt(
                socket_value,
                IPPROTO_TCP,
                TCP_NODELAY,
                (const char*)&enabled,
                sizeof(enabled)
            )
            != 0) {
            printf("nodelay=%d\n", WSAGetLastError());
            return 6;
        }
    }
    if (requested_send_buffer > 0
        && setsockopt(
               socket_value,
               SOL_SOCKET,
               SO_SNDBUF,
               (const char*)&requested_send_buffer,
               sizeof(requested_send_buffer)
           ) != 0) {
        printf("sndbuf-set=%d\n", WSAGetLastError());
        return 8;
    }
    getsockopt(socket_value, SOL_SOCKET, SO_SNDBUF, (char*)&actual_send_buffer, &option_length);
    printf("sndbuf=%d\n", actual_send_buffer);
    memset(buffer, 'x', sizeof(buffer));
    start = GetTickCount();
    while (remaining != 0UL) {
        const int wanted = (int)(remaining < sizeof(buffer) ? remaining : sizeof(buffer));
        const int sent = send(socket_value, buffer, wanted, 0);
        if (sent <= 0) {
            printf("send=%d error=%d\n", sent, WSAGetLastError());
            return 7;
        }
        remaining -= (unsigned long)sent;
    }
    shutdown(socket_value, SD_SEND);
    end = GetTickCount();
    printf("sent 4194304 bytes in %lu ms\n", end - start);
    closesocket(socket_value);
    WSACleanup();
    return 0;
}
