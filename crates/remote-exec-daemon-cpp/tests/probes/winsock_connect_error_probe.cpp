#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <windows.h>
#include <winsock.h>

static const unsigned long CONNECT_READY_TIMEOUT_MS = 15000UL;
static const unsigned long CHECKPOINTS_MS[] =
    {10UL, 25UL, 50UL, 100UL, 250UL, 500UL, 1000UL, 2000UL, 5000UL, 10000UL, 15000UL};

static const char* socket_error_name(int error) {
    switch (error) {
    case 0:
        return "none";
    case WSAEWOULDBLOCK:
        return "WSAEWOULDBLOCK";
    case WSAEINPROGRESS:
        return "WSAEINPROGRESS";
    case WSAEALREADY:
        return "WSAEALREADY";
    case WSAECONNREFUSED:
        return "WSAECONNREFUSED";
    case WSAENOTCONN:
        return "WSAENOTCONN";
    case WSAETIMEDOUT:
        return "WSAETIMEDOUT";
    default:
        return "other";
    }
}

static void print_error(const char* label, int error) {
    printf("%s=%s(%d)", label, socket_error_name(error), error);
}

static int closed_loopback_address(struct sockaddr_in* address) {
    SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    int address_length = sizeof(*address);
    if (listener == INVALID_SOCKET) {
        printf("reserve_socket_error=%d\n", WSAGetLastError());
        return 0;
    }

    memset(address, 0, sizeof(*address));
    address->sin_family = AF_INET;
    address->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address->sin_port = 0;
    if (bind(listener, (struct sockaddr*)address, sizeof(*address)) == SOCKET_ERROR) {
        printf("reserve_bind_error=%d\n", WSAGetLastError());
        closesocket(listener);
        return 0;
    }
    if (getsockname(listener, (struct sockaddr*)address, &address_length) == SOCKET_ERROR) {
        printf("reserve_getsockname_error=%d\n", WSAGetLastError());
        closesocket(listener);
        return 0;
    }
    closesocket(listener);
    return 1;
}

static int query_socket_error(SOCKET socket_value, int* socket_error) {
    int length = sizeof(*socket_error);
    *socket_error = 0;
    if (getsockopt(socket_value, SOL_SOCKET, SO_ERROR, (char*)socket_error, &length)
        == SOCKET_ERROR) {
        return WSAGetLastError();
    }
    return 0;
}

static int run_attempt(int attempt) {
    struct sockaddr_in address;
    SOCKET socket_value;
    u_long nonblocking = 1UL;
    int connect_error;
    int socket_error;
    int query_error;
    int selected;
    fd_set write_set;
    fd_set exception_set;
    struct timeval timeout;
    unsigned long started;
    unsigned long selected_at;
    unsigned long previous_checkpoint = 0UL;
    unsigned long checkpoint;
    unsigned int i;

    if (!closed_loopback_address(&address))
        return 0;
    socket_value = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (socket_value == INVALID_SOCKET) {
        printf("attempt=%d socket_error=%d\n", attempt, WSAGetLastError());
        return 0;
    }
    if (ioctlsocket(socket_value, FIONBIO, &nonblocking) == SOCKET_ERROR) {
        printf("attempt=%d nonblocking_error=%d\n", attempt, WSAGetLastError());
        closesocket(socket_value);
        return 0;
    }

    started = GetTickCount();
    if (connect(socket_value, (struct sockaddr*)&address, sizeof(address)) == 0) {
        printf(
            "attempt=%d unexpected_connected=1 elapsed_ms=%lu\n",
            attempt,
            GetTickCount() - started
        );
        closesocket(socket_value);
        return 1;
    }
    connect_error = WSAGetLastError();
    printf("attempt=%d port=%u ", attempt, (unsigned int)ntohs(address.sin_port));
    print_error("connect_error", connect_error);
    printf("\n");
    if (connect_error != WSAEWOULDBLOCK && connect_error != WSAEINPROGRESS
        && connect_error != WSAEALREADY) {
        closesocket(socket_value);
        return 1;
    }

    FD_ZERO(&write_set);
    FD_ZERO(&exception_set);
    FD_SET(socket_value, &write_set);
    FD_SET(socket_value, &exception_set);
    timeout.tv_sec = (long)(CONNECT_READY_TIMEOUT_MS / 1000UL);
    timeout.tv_usec = (long)((CONNECT_READY_TIMEOUT_MS % 1000UL) * 1000UL);
    selected = select(0, NULL, &write_set, &exception_set, &timeout);
    selected_at = GetTickCount();
    if (selected == SOCKET_ERROR) {
        printf(
            "attempt=%d select_error=%d elapsed_ms=%lu\n",
            attempt,
            WSAGetLastError(),
            selected_at - started
        );
        closesocket(socket_value);
        return 1;
    }
    if (selected == 0) {
        printf(
            "attempt=%d select_timeout=%lu elapsed_ms=%lu\n",
            attempt,
            CONNECT_READY_TIMEOUT_MS,
            selected_at - started
        );
        closesocket(socket_value);
        return 1;
    }

    printf(
        "attempt=%d ready_elapsed_ms=%lu writable=%d exceptional=%d\n",
        attempt,
        selected_at - started,
        FD_ISSET(socket_value, &write_set) ? 1 : 0,
        FD_ISSET(socket_value, &exception_set) ? 1 : 0
    );
    query_error = query_socket_error(socket_value, &socket_error);
    if (query_error != 0) {
        printf("attempt=%d t=0 so_error_query_error=%d\n", attempt, query_error);
        closesocket(socket_value);
        return 1;
    }
    printf("attempt=%d t=0 ", attempt);
    print_error("SO_ERROR", socket_error);
    printf("\n");
    if (socket_error != 0 || !FD_ISSET(socket_value, &exception_set)) {
        closesocket(socket_value);
        return 1;
    }

    for (i = 0U; i < sizeof(CHECKPOINTS_MS) / sizeof(CHECKPOINTS_MS[0]); ++i) {
        checkpoint = CHECKPOINTS_MS[i];
        if (checkpoint <= previous_checkpoint)
            continue;
        Sleep(checkpoint - previous_checkpoint);
        previous_checkpoint = checkpoint;
        query_error = query_socket_error(socket_value, &socket_error);
        if (query_error != 0) {
            printf("attempt=%d t=%lu so_error_query_error=%d\n", attempt, checkpoint, query_error);
            break;
        }
        printf("attempt=%d t=%lu ", attempt, checkpoint);
        print_error("SO_ERROR", socket_error);
        printf("\n");
        if (socket_error != 0)
            break;
    }
    closesocket(socket_value);
    return 1;
}

int main(int argc, char** argv) {
    WSADATA data;
    int attempts = 3;
    int completed = 0;
    int i;
    int startup;

    if (argc > 2) {
        printf("usage: wsaerr.exe [attempts]\n");
        return 2;
    }
    if (argc == 2) {
        attempts = atoi(argv[1]);
        if (attempts < 1 || attempts > 50) {
            printf("attempts must be between 1 and 50\n");
            return 2;
        }
    }

    startup = WSAStartup(MAKEWORD(1, 1), &data);
    if (startup != 0) {
        printf("WSAStartup_error=%d\n", startup);
        return 3;
    }
    printf(
        "winsock_version=%u.%u attempts=%d max_after_ready_ms=%lu "
        "checkpoints=0,10,25,50,100,250,500,1000,2000,5000,10000,15000\n",
        LOBYTE(data.wVersion),
        HIBYTE(data.wVersion),
        attempts,
        CHECKPOINTS_MS[(sizeof(CHECKPOINTS_MS) / sizeof(CHECKPOINTS_MS[0])) - 1U]
    );
    for (i = 1; i <= attempts; ++i) {
        if (run_attempt(i))
            ++completed;
    }
    WSACleanup();
    printf("completed=%d/%d\n", completed, attempts);
    return completed == attempts ? 0 : 1;
}
