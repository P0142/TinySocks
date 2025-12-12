#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <process.h>

#pragma comment(lib, "ws2_32.lib")

#define BUFFER_SIZE 8192
#define ATYP_IPV4 1
#define ATYP_DOMAIN 3
#define ATYP_IPV6 4

// Optional debug output (disable with -DNDEBUG for smaller binary)
#ifdef NDEBUG
#define DEBUG_PRINT(...)
#else
#define DEBUG_PRINT(...) printf(__VA_ARGS__)
#endif

typedef struct {
    char *server_ip;
    int control_port;
    int tunnel_port;
} tunnel_args_t;

// Inline helper functions
static inline void send_error_response(SOCKET fd) {
    unsigned char resp = 1;
    send(fd, (char *)&resp, 1, 0);
}
static inline void send_success_response(SOCKET fd) {
    unsigned char resp = 0;
    send(fd, (char *)&resp, 1, 0);
}
static inline int relay_data(SOCKET from_fd, SOCKET to_fd, char *buffer, int buffer_size) {
    int n = recv(from_fd, buffer, buffer_size, 0);
    
    // Check for connection errors
    if (n < 0) {
        return (WSAGetLastError() == WSAEWOULDBLOCK) ? 1 : 0;
    }
    if (n == 0) {
        return 0;  // Connection closed
    }
    
    // Send all data
    int total_sent = 0;
    while (total_sent < n) {
        int sent = send(to_fd, buffer + total_sent, n - total_sent, 0);
        
        if (sent == SOCKET_ERROR) {
            if (WSAGetLastError() == WSAEWOULDBLOCK) continue;
            return 0;  // Send failed
        }
        
        total_sent += sent;
    }
    
    return 1;  // Success
}

unsigned __stdcall tunnel_thread(void *arg) {
    tunnel_args_t *args = (tunnel_args_t *)arg;
    SOCKET server_fd = INVALID_SOCKET;
    SOCKET target_fd = INVALID_SOCKET;
    int ret = 1;

    DEBUG_PRINT("[THREAD] Starting new tunnel\n");

    // Connect to server tunnel port
    server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd == INVALID_SOCKET) {
        fprintf(stderr, "[THREAD] Failed to create socket\n");
        goto cleanup;
    }

    struct sockaddr_in server_addr;
    memset(&server_addr, 0, sizeof(server_addr));
    server_addr.sin_family = AF_INET;
    server_addr.sin_port = htons(args->tunnel_port);
    inet_pton(AF_INET, args->server_ip, &server_addr.sin_addr);

    DEBUG_PRINT("[THREAD] Connecting to server %s:%d\n", args->server_ip, args->tunnel_port);
    if (connect(server_fd, (struct sockaddr *)&server_addr, sizeof(server_addr)) == SOCKET_ERROR) {
        fprintf(stderr, "[THREAD] Cannot connect to server: %d\n", WSAGetLastError());
        goto cleanup;
    }

    DEBUG_PRINT("[THREAD] Connected, waiting for request\n");

    // Receive connection request from server
    unsigned char request[512];
    int n = recv(server_fd, (char *)request, sizeof(request), 0);
    if (n <= 0) {
        fprintf(stderr, "[THREAD] Failed to receive request (n=%d, error=%d)\n", n, WSAGetLastError());
        goto cleanup;
    }

    DEBUG_PRINT("[THREAD] Received request (%d bytes)\n", n);

    // Parse request: [ATYP][address][port]
    unsigned char atyp = request[0];
    char target_host[256] = {0};
    int target_port = 0;

    switch (atyp) {
        case ATYP_IPV4:
            sprintf(target_host, "%d.%d.%d.%d",
                    request[1], request[2], request[3], request[4]);
            target_port = (request[5] << 8) | request[6];
            break;
        
        case ATYP_DOMAIN: {
            int len = request[1];
            memcpy(target_host, &request[2], len);
            target_host[len] = '\0';
            target_port = (request[2 + len] << 8) | request[3 + len];
            break;
        }
        
        case ATYP_IPV6:
            fprintf(stderr, "[THREAD] IPv6 not supported\n");
            send_error_response(server_fd);
            goto cleanup;
        
        default:
            fprintf(stderr, "[THREAD] Unknown address type: %d\n", atyp);
            send_error_response(server_fd);
            goto cleanup;
    }

    DEBUG_PRINT("[THREAD] Target: %s:%d\n", target_host, target_port);

    // Connect to target on local network
    target_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (target_fd == INVALID_SOCKET) {
        fprintf(stderr, "[THREAD] Failed to create target socket\n");
        send_error_response(server_fd);
        goto cleanup;
    }

    struct sockaddr_in target_addr;
    memset(&target_addr, 0, sizeof(target_addr));
    target_addr.sin_family = AF_INET;
    target_addr.sin_port = htons(target_port);

    // Try as IP first, then resolve as hostname
    if (inet_pton(AF_INET, target_host, &target_addr.sin_addr) != 1) {
        struct addrinfo hints, *result;
        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;

        if (getaddrinfo(target_host, NULL, &hints, &result) != 0) {
            fprintf(stderr, "[THREAD] Failed to resolve: %s\n", target_host);
            send_error_response(server_fd);
            goto cleanup;
        }

        memcpy(&target_addr, result->ai_addr, sizeof(struct sockaddr_in));
        target_addr.sin_port = htons(target_port);
        freeaddrinfo(result);
    }

    DEBUG_PRINT("[THREAD] Connecting to target...\n");
    if (connect(target_fd, (struct sockaddr *)&target_addr, sizeof(target_addr)) == SOCKET_ERROR) {
        fprintf(stderr, "[THREAD] Cannot connect to target: %d\n", WSAGetLastError());
        send_error_response(server_fd);
        goto cleanup;
    }

    DEBUG_PRINT("[THREAD] Connected! Sending success\n");

    // Send success response
    send_success_response(server_fd);

    // Set non-blocking
    u_long mode = 1;
    ioctlsocket(server_fd, FIONBIO, &mode);
    ioctlsocket(target_fd, FIONBIO, &mode);

    DEBUG_PRINT("[THREAD] Relaying data...\n");

    // Relay data bidirectionally
    char buffer[BUFFER_SIZE];
    while (1) {
        fd_set read_fds;
        FD_ZERO(&read_fds);
        FD_SET(server_fd, &read_fds);
        FD_SET(target_fd, &read_fds);

        struct timeval tv = {1, 0};
        int activity = select(0, &read_fds, NULL, NULL, &tv);
        
        if (activity == SOCKET_ERROR) break;
        if (activity == 0) continue;  // Timeout, no activity

        // Server -> Target
        if (FD_ISSET(server_fd, &read_fds)) {
            if (!relay_data(server_fd, target_fd, buffer, sizeof(buffer))) {
                break;
            }
        }

        // Target -> Server
        if (FD_ISSET(target_fd, &read_fds)) {
            if (!relay_data(target_fd, server_fd, buffer, sizeof(buffer))) {
                break;
            }
        }
    }

    DEBUG_PRINT("[THREAD] Relay ended\n");
    ret = 0;

cleanup:
    if (server_fd != INVALID_SOCKET) closesocket(server_fd);
    if (target_fd != INVALID_SOCKET) closesocket(target_fd);
    free(args->server_ip);
    free(args);
    return ret;
}

// Control connection handler
unsigned __stdcall control_thread(void *arg) {
    tunnel_args_t *main_args = (tunnel_args_t *)arg;
    SOCKET control_fd = INVALID_SOCKET;
    
    while (1) {
        // Connect to server control port
        control_fd = socket(AF_INET, SOCK_STREAM, 0);
        if (control_fd == INVALID_SOCKET) {
            fprintf(stderr, "[CONTROL] Failed to create socket\n");
            Sleep(5000);
            continue;
        }

        struct sockaddr_in server_addr;
        memset(&server_addr, 0, sizeof(server_addr));
        server_addr.sin_family = AF_INET;
        server_addr.sin_port = htons(main_args->control_port);
        inet_pton(AF_INET, main_args->server_ip, &server_addr.sin_addr);

        DEBUG_PRINT("[CONTROL] Connecting to %s:%d\n", main_args->server_ip, main_args->control_port);
        if (connect(control_fd, (struct sockaddr *)&server_addr, sizeof(server_addr)) == SOCKET_ERROR) {
            fprintf(stderr, "[CONTROL] Connect failed: %d, retrying in 5s...\n", WSAGetLastError());
            closesocket(control_fd);
            Sleep(5000);
            continue;
        }

        DEBUG_PRINT("[CONTROL] Connected! Listening for tunnel requests...\n");

        // Wait for server to send 'T' (tunnel needed) or keepalive
        while (1) {
            char signal;
            int n = recv(control_fd, &signal, 1, 0);
            
            if (n <= 0) {
                DEBUG_PRINT("[CONTROL] Connection lost: %d\n", WSAGetLastError());
                closesocket(control_fd);
                break;
            }

            if (signal == 'T') {
                DEBUG_PRINT("[CONTROL] Server requests new tunnel\n");
                
                // Spawn a new tunnel thread
                tunnel_args_t *args = (tunnel_args_t *)malloc(sizeof(tunnel_args_t));
                args->server_ip = _strdup(main_args->server_ip);
                args->control_port = main_args->control_port;
                args->tunnel_port = main_args->tunnel_port;

                HANDLE thread = (HANDLE)_beginthreadex(NULL, 0, tunnel_thread, args, 0, NULL);
                if (thread) {
                    CloseHandle(thread);
                } else {
                    free(args->server_ip);
                    free(args);
                }
            }
        }
    }

    return 0;
}

int main(int argc, char *argv[]) {
    if (argc != 4) {
        fprintf(stderr, "Usage: %s <server_ip> <control_port> <tunnel_port>\n", argv[0]);
        return 1;
    }

    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        fprintf(stderr, "WSAStartup failed\n");
        return 1;
    }

    tunnel_args_t *args = (tunnel_args_t *)malloc(sizeof(tunnel_args_t));
    args->server_ip = _strdup(argv[1]);
    args->control_port = atoi(argv[2]);
    args->tunnel_port = atoi(argv[3]);

    printf("=== SOCKS5 Reverse Proxy Client ===\n");
    printf("Server: %s\n", args->server_ip);
    printf("Control port: %d\n", args->control_port);
    printf("Tunnel port: %d\n", args->tunnel_port);
    printf("\n");

    // Start control connection thread
    HANDLE thread = (HANDLE)_beginthreadex(NULL, 0, control_thread, args, 0, NULL);
    if (!thread) {
        fprintf(stderr, "Failed to create control thread\n");
        return 1;
    }

    // Wait forever
    WaitForSingleObject(thread, INFINITE);
    CloseHandle(thread);

    WSACleanup();
    return 0;
}