#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <pthread.h>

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
static inline void send_error_response(int fd) {
    unsigned char resp = 1;
    send(fd, &resp, 1, 0);
}

static inline void send_success_response(int fd) {
    unsigned char resp = 0;
    send(fd, &resp, 1, 0);
}

static inline int set_nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags == -1) return -1;
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static inline int relay_data(int from_fd, int to_fd, char *buffer, int buffer_size) {
    ssize_t n = recv(from_fd, buffer, buffer_size, 0);
    
    // Check for connection errors
    if (n < 0) {
        return (errno == EAGAIN || errno == EWOULDBLOCK) ? 1 : 0;
    }
    if (n == 0) {
        return 0;  // Connection closed
    }
    
    // Send all data
    ssize_t total_sent = 0;
    while (total_sent < n) {
        ssize_t sent = send(to_fd, buffer + total_sent, n - total_sent, 0);
        
        if (sent < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
            return 0;  // Send failed
        }
        
        total_sent += sent;
    }
    
    return 1;  // Success
}

void *tunnel_thread(void *arg) {
    tunnel_args_t *args = (tunnel_args_t *)arg;
    int server_fd = -1;
    int target_fd = -1;

    DEBUG_PRINT("[THREAD] Starting new tunnel\n");

    // Connect to server tunnel port
    server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd < 0) {
        fprintf(stderr, "[THREAD] Failed to create socket\n");
        goto cleanup;
    }

    struct sockaddr_in server_addr;
    memset(&server_addr, 0, sizeof(server_addr));
    server_addr.sin_family = AF_INET;
    server_addr.sin_port = htons(args->tunnel_port);
    inet_pton(AF_INET, args->server_ip, &server_addr.sin_addr);

    DEBUG_PRINT("[THREAD] Connecting to server %s:%d\n", args->server_ip, args->tunnel_port);
    if (connect(server_fd, (struct sockaddr *)&server_addr, sizeof(server_addr)) < 0) {
        fprintf(stderr, "[THREAD] Cannot connect to server: %s\n", strerror(errno));
        goto cleanup;
    }

    DEBUG_PRINT("[THREAD] Connected, waiting for request\n");

    // Receive connection request from server
    unsigned char request[512];
    ssize_t n = recv(server_fd, request, sizeof(request), 0);
    if (n <= 0) {
        fprintf(stderr, "[THREAD] Failed to receive request (n=%zd, error=%s)\n", n, strerror(errno));
        goto cleanup;
    }

    DEBUG_PRINT("[THREAD] Received request (%zd bytes)\n", n);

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
    if (target_fd < 0) {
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
    if (connect(target_fd, (struct sockaddr *)&target_addr, sizeof(target_addr)) < 0) {
        fprintf(stderr, "[THREAD] Cannot connect to target: %s\n", strerror(errno));
        send_error_response(server_fd);
        goto cleanup;
    }

    DEBUG_PRINT("[THREAD] Connected! Sending success\n");

    // Send success response
    send_success_response(server_fd);

    // Set non-blocking
    set_nonblocking(server_fd);
    set_nonblocking(target_fd);

    DEBUG_PRINT("[THREAD] Relaying data...\n");

    // Relay data bidirectionally
    char buffer[BUFFER_SIZE];
    while (1) {
        fd_set read_fds;
        FD_ZERO(&read_fds);
        FD_SET(server_fd, &read_fds);
        FD_SET(target_fd, &read_fds);

        int max_fd = (server_fd > target_fd) ? server_fd : target_fd;
        struct timeval tv = {1, 0};
        int activity = select(max_fd + 1, &read_fds, NULL, NULL, &tv);
        
        if (activity < 0) {
            if (errno != EINTR) break;
            continue;
        }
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

cleanup:
    if (server_fd >= 0) close(server_fd);
    if (target_fd >= 0) close(target_fd);
    free(args->server_ip);
    free(args);
    return NULL;
}

// Control connection handler
void *control_thread(void *arg) {
    tunnel_args_t *main_args = (tunnel_args_t *)arg;
    int control_fd = -1;
    
    while (1) {
        // Connect to server control port
        control_fd = socket(AF_INET, SOCK_STREAM, 0);
        if (control_fd < 0) {
            fprintf(stderr, "[CONTROL] Failed to create socket\n");
            sleep(5);
            continue;
        }

        struct sockaddr_in server_addr;
        memset(&server_addr, 0, sizeof(server_addr));
        server_addr.sin_family = AF_INET;
        server_addr.sin_port = htons(main_args->control_port);
        inet_pton(AF_INET, main_args->server_ip, &server_addr.sin_addr);

        DEBUG_PRINT("[CONTROL] Connecting to %s:%d\n", main_args->server_ip, main_args->control_port);
        if (connect(control_fd, (struct sockaddr *)&server_addr, sizeof(server_addr)) < 0) {
            fprintf(stderr, "[CONTROL] Connect failed: %s, retrying in 5s...\n", strerror(errno));
            close(control_fd);
            sleep(5);
            continue;
        }

        DEBUG_PRINT("[CONTROL] Connected! Listening for tunnel requests...\n");

        // Wait for server to send 'T' (tunnel needed) or keepalive
        while (1) {
            char signal;
            ssize_t n = recv(control_fd, &signal, 1, 0);
            
            if (n <= 0) {
                DEBUG_PRINT("[CONTROL] Connection lost: %s\n", strerror(errno));
                close(control_fd);
                break;
            }

            if (signal == 'T') {
                DEBUG_PRINT("[CONTROL] Server requests new tunnel\n");
                
                // Spawn a new tunnel thread
                tunnel_args_t *args = (tunnel_args_t *)malloc(sizeof(tunnel_args_t));
                args->server_ip = strdup(main_args->server_ip);
                args->control_port = main_args->control_port;
                args->tunnel_port = main_args->tunnel_port;

                pthread_t thread;
                if (pthread_create(&thread, NULL, tunnel_thread, args) == 0) {
                    pthread_detach(thread);
                } else {
                    free(args->server_ip);
                    free(args);
                }
            }
        }
    }

    return NULL;
}

int main(int argc, char *argv[]) {
    if (argc != 4) {
        fprintf(stderr, "Usage: %s <server_ip> <control_port> <tunnel_port>\n", argv[0]);
        return 1;
    }

    tunnel_args_t *args = (tunnel_args_t *)malloc(sizeof(tunnel_args_t));
    args->server_ip = strdup(argv[1]);
    args->control_port = atoi(argv[2]);
    args->tunnel_port = atoi(argv[3]);

    printf("=== SOCKS5 Reverse Proxy Client ===\n");
    printf("Server: %s\n", args->server_ip);
    printf("Control port: %d\n", args->control_port);
    printf("Tunnel port: %d\n", args->tunnel_port);
    printf("\n");

    // Start control connection thread
    pthread_t thread;
    if (pthread_create(&thread, NULL, control_thread, args) != 0) {
        fprintf(stderr, "Failed to create control thread\n");
        return 1;
    }

    // Wait forever
    pthread_join(thread, NULL);

    return 0;
}