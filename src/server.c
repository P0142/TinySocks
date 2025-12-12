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

#define BUFFER_SIZE 8192
#define MAX_CONNECTIONS 100
#define SOCKS5_VERSION 5
#define SOCKS5_CMD_CONNECT 1
#define ATYP_IPV4 1
#define ATYP_DOMAIN 3
#define ATYP_IPV6 4

// Optional debug output (disable with -DNDEBUG for smaller binary)
#ifdef NDEBUG
#define DEBUG_PRINT(...)
#else
#define DEBUG_PRINT(...) printf(__VA_ARGS__)
#endif

// Each SOCKS connection gets paired with a tunnel connection
typedef struct {
    int socks_fd;
    int tunnel_fd;
    int in_use;
} connection_pair_t;

// Control connection from client
typedef struct {
    int fd;
    int in_use;
} control_connection_t;

// Inline helper functions
static inline int set_nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags == -1) return -1;
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static inline void send_socks_error(int fd, unsigned char error_code) {
    unsigned char error[10] = {SOCKS5_VERSION, error_code, 0, 1, 0, 0, 0, 0, 0, 0};
    send(fd, error, 10, 0);
}

static inline void close_connection_pair(connection_pair_t *conn) {
    close(conn->socks_fd);
    close(conn->tunnel_fd);
    conn->in_use = 0;
}

int main(int argc, char *argv[]) {
    if (argc != 4) {
        fprintf(stderr, "Usage: %s <control_port> <tunnel_port> <socks_port>\n", argv[0]);
        fprintf(stderr, "  control_port: Port for client persistent connection\n");
        fprintf(stderr, "  tunnel_port: Port for client tunnel connections\n");
        fprintf(stderr, "  socks_port: SOCKS5 port for browsers/apps\n");
        return 1;
    }

    int control_port = atoi(argv[1]);
    int tunnel_port = atoi(argv[2]);
    int socks_port = atoi(argv[3]);
    
    int control_fd, tunnel_fd, socks_fd;
    struct sockaddr_in control_addr, tunnel_addr, socks_addr;
    connection_pair_t connections[MAX_CONNECTIONS] = {0};
    control_connection_t control_conn = {0};

    // Create control socket (persistent connection)
    if ((control_fd = socket(AF_INET, SOCK_STREAM, 0)) < 0) {
        perror("control socket");
        return 1;
    }

    int opt = 1;
    setsockopt(control_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    memset(&control_addr, 0, sizeof(control_addr));
    control_addr.sin_family = AF_INET;
    control_addr.sin_addr.s_addr = INADDR_ANY;
    control_addr.sin_port = htons(control_port);

    if (bind(control_fd, (struct sockaddr *)&control_addr, sizeof(control_addr)) < 0) {
        perror("bind control");
        return 1;
    }

    if (listen(control_fd, 5) < 0) {
        perror("listen control");
        return 1;
    }

    // Create tunnel socket (on-demand connections)
    if ((tunnel_fd = socket(AF_INET, SOCK_STREAM, 0)) < 0) {
        perror("tunnel socket");
        return 1;
    }

    setsockopt(tunnel_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    memset(&tunnel_addr, 0, sizeof(tunnel_addr));
    tunnel_addr.sin_family = AF_INET;
    tunnel_addr.sin_addr.s_addr = INADDR_ANY;
    tunnel_addr.sin_port = htons(tunnel_port);

    if (bind(tunnel_fd, (struct sockaddr *)&tunnel_addr, sizeof(tunnel_addr)) < 0) {
        perror("bind tunnel");
        return 1;
    }

    if (listen(tunnel_fd, 50) < 0) {
        perror("listen tunnel");
        return 1;
    }

    // Create SOCKS socket
    if ((socks_fd = socket(AF_INET, SOCK_STREAM, 0)) < 0) {
        perror("socks socket");
        return 1;
    }

    setsockopt(socks_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    memset(&socks_addr, 0, sizeof(socks_addr));
    socks_addr.sin_family = AF_INET;
    socks_addr.sin_addr.s_addr = INADDR_ANY;
    socks_addr.sin_port = htons(socks_port);

    if (bind(socks_fd, (struct sockaddr *)&socks_addr, sizeof(socks_addr)) < 0) {
        perror("bind socks");
        return 1;
    }

    if (listen(socks_fd, 50) < 0) {
        perror("listen socks");
        return 1;
    }

    printf("=== SOCKS5 Reverse Proxy Server ===\n");
    printf("Control port: %d\n", control_port);
    printf("Tunnel port: %d\n", tunnel_port);
    printf("SOCKS5 port: %d\n", socks_port);
    DEBUG_PRINT("Waiting for connections...\n\n");

    fd_set read_fds;
    int max_fd;

    while (1) {
        FD_ZERO(&read_fds);
        FD_SET(control_fd, &read_fds);
        FD_SET(tunnel_fd, &read_fds);
        FD_SET(socks_fd, &read_fds);
        max_fd = control_fd;
        if (tunnel_fd > max_fd) max_fd = tunnel_fd;
        if (socks_fd > max_fd) max_fd = socks_fd;

        // Add control connection if active
        if (control_conn.in_use) {
            FD_SET(control_conn.fd, &read_fds);
            if (control_conn.fd > max_fd) max_fd = control_conn.fd;
        }

        // Add all active connections
        for (int i = 0; i < MAX_CONNECTIONS; i++) {
            if (connections[i].in_use) {
                FD_SET(connections[i].socks_fd, &read_fds);
                FD_SET(connections[i].tunnel_fd, &read_fds);
                if (connections[i].socks_fd > max_fd) max_fd = connections[i].socks_fd;
                if (connections[i].tunnel_fd > max_fd) max_fd = connections[i].tunnel_fd;
            }
        }

        struct timeval tv = {1, 0};
        if (select(max_fd + 1, &read_fds, NULL, NULL, &tv) < 0) {
            if (errno != EINTR) perror("select");
            continue;
        }

        // Check for control connection
        if (FD_ISSET(control_fd, &read_fds)) {
            struct sockaddr_in client_addr;
            socklen_t addr_len = sizeof(client_addr);
            int new_control = accept(control_fd, (struct sockaddr *)&client_addr, &addr_len);
            
            if (new_control >= 0) {
                if (control_conn.in_use) {
                    DEBUG_PRINT("[CONTROL] Replacing existing control connection\n");
                    close(control_conn.fd);
                }
                control_conn.fd = new_control;
                control_conn.in_use = 1;
                DEBUG_PRINT("[CONTROL] Client connected from %s:%d\n",
                       inet_ntoa(client_addr.sin_addr), ntohs(client_addr.sin_port));
            }
        }

        // Check for new SOCKS5 connection
        if (FD_ISSET(socks_fd, &read_fds)) {
            struct sockaddr_in client_addr;
            socklen_t addr_len = sizeof(client_addr);
            int new_socks = accept(socks_fd, (struct sockaddr *)&client_addr, &addr_len);
            
            if (new_socks >= 0) {
                DEBUG_PRINT("[SOCKS] New connection from %s:%d\n",
                       inet_ntoa(client_addr.sin_addr), ntohs(client_addr.sin_port));

                if (!control_conn.in_use) {
                    DEBUG_PRINT("[SOCKS] No client connected\n");
                    close(new_socks);
                    continue;
                }

                // Handle SOCKS5 handshake
                unsigned char buffer[512];
                ssize_t n = recv(new_socks, buffer, sizeof(buffer), 0);
                
                if (n < 2 || buffer[0] != SOCKS5_VERSION) {
                    DEBUG_PRINT("[SOCKS] Invalid handshake\n");
                    close(new_socks);
                    continue;
                }

                // Send "no authentication required"
                unsigned char response[2] = {SOCKS5_VERSION, 0};
                send(new_socks, response, 2, 0);

                // Read SOCKS5 request
                n = recv(new_socks, buffer, sizeof(buffer), 0);
                if (n < 4 || buffer[0] != SOCKS5_VERSION) {
                    DEBUG_PRINT("[SOCKS] Invalid request\n");
                    close(new_socks);
                    continue;
                }

                unsigned char cmd = buffer[1];
                unsigned char atyp = buffer[3];

                if (cmd != SOCKS5_CMD_CONNECT) {
                    DEBUG_PRINT("[SOCKS] Unsupported command: %d\n", cmd);
                    send_socks_error(new_socks, 7);
                    close(new_socks);
                    continue;
                }

                // Extract target for logging and calculate request length
                char target[256] = {0};
                int target_port = 0;
                int req_len = 0;
                
                switch (atyp) {
                    case ATYP_IPV4:
                        sprintf(target, "%d.%d.%d.%d", buffer[4], buffer[5], buffer[6], buffer[7]);
                        target_port = (buffer[8] << 8) | buffer[9];
                        req_len = 1 + 4 + 2;
                        break;
                    
                    case ATYP_DOMAIN: {
                        int len = buffer[4];
                        memcpy(target, &buffer[5], len);
                        target[len] = '\0';
                        target_port = (buffer[5 + len] << 8) | buffer[6 + len];
                        req_len = 1 + 1 + len + 2;
                        break;
                    }
                    
                    case ATYP_IPV6:
                        DEBUG_PRINT("[SOCKS] IPv6 not supported\n");
                        send_socks_error(new_socks, 8);
                        close(new_socks);
                        continue;
                    
                    default:
                        DEBUG_PRINT("[SOCKS] Unknown address type: %d\n", atyp);
                        send_socks_error(new_socks, 8);
                        close(new_socks);
                        continue;
                }
                
                DEBUG_PRINT("[SOCKS] Request: %s:%d\n", target, target_port);
                (void)target;  // Suppress unused warning in release builds
                (void)target_port;

                // Signal client to create tunnel
                DEBUG_PRINT("[TUNNEL] Signaling client...\n");
                char signal = 'T';
                if (send(control_conn.fd, &signal, 1, 0) <= 0) {
                    DEBUG_PRINT("[TUNNEL] Failed to signal client\n");
                    send_socks_error(new_socks, 1);
                    close(new_socks);
                    control_conn.in_use = 0;
                    close(control_conn.fd);
                    continue;
                }

                // Wait for tunnel connection
                DEBUG_PRINT("[TUNNEL] Waiting for tunnel connection...\n");
                fd_set accept_fds;
                FD_ZERO(&accept_fds);
                FD_SET(tunnel_fd, &accept_fds);
                struct timeval timeout = {10, 0};
                
                int select_result = select(tunnel_fd + 1, &accept_fds, NULL, NULL, &timeout);
                if (select_result <= 0) {
                    DEBUG_PRINT("[TUNNEL] Timeout waiting for tunnel\n");
                    send_socks_error(new_socks, 1);
                    close(new_socks);
                    continue;
                }

                int new_tunnel = accept(tunnel_fd, NULL, NULL);
                if (new_tunnel < 0) {
                    DEBUG_PRINT("[TUNNEL] Failed to accept: %s\n", strerror(errno));
                    send_socks_error(new_socks, 1);
                    close(new_socks);
                    continue;
                }

                DEBUG_PRINT("[TUNNEL] Tunnel connected (fd=%d)\n", new_tunnel);

                // Send connection request (already calculated req_len in switch)
                unsigned char request[512];
                memcpy(request, &buffer[3], req_len);
                
                DEBUG_PRINT("[TUNNEL] Sending %d bytes\n", req_len);
                if (send(new_tunnel, request, req_len, 0) <= 0) {
                    DEBUG_PRINT("[TUNNEL] Send failed: %s\n", strerror(errno));
                    send_socks_error(new_socks, 1);
                    close(new_socks);
                    close(new_tunnel);
                    continue;
                }

                // Wait for response
                DEBUG_PRINT("[TUNNEL] Waiting for response...\n");
                unsigned char resp;
                n = recv(new_tunnel, &resp, 1, 0);
                DEBUG_PRINT("[TUNNEL] Response: n=%zd, resp=%d\n", n, resp);
                
                if (n <= 0 || resp != 0) {
                    DEBUG_PRINT("[TUNNEL] Connection failed\n");
                    send_socks_error(new_socks, 1);
                    close(new_socks);
                    close(new_tunnel);
                    continue;
                }

                // Success
                unsigned char success[10] = {SOCKS5_VERSION, 0, 0, 1, 0, 0, 0, 0, 0, 0};
                send(new_socks, success, 10, 0);

                // Store connection
                int stored = 0;
                for (int i = 0; i < MAX_CONNECTIONS; i++) {
                    if (!connections[i].in_use) {
                        connections[i].socks_fd = new_socks;
                        connections[i].tunnel_fd = new_tunnel;
                        connections[i].in_use = 1;
                        set_nonblocking(new_socks);
                        set_nonblocking(new_tunnel);
                        stored = 1;
                        DEBUG_PRINT("[RELAY] Tunnel established (slot %d)\n\n", i);
                        break;
                    }
                }
                
                if (!stored) {
                    DEBUG_PRINT("[ERROR] No slots available\n");
                    close(new_socks);
                    close(new_tunnel);
                }
            }
        }

        // Relay data for active connections
        for (int i = 0; i < MAX_CONNECTIONS; i++) {
            if (!connections[i].in_use) continue;

            int close_conn = 0;

            // SOCKS -> Tunnel
            if (FD_ISSET(connections[i].socks_fd, &read_fds)) {
                char buffer[BUFFER_SIZE];
                ssize_t n = recv(connections[i].socks_fd, buffer, sizeof(buffer), 0);
                close_conn = (n <= 0 || send(connections[i].tunnel_fd, buffer, n, 0) <= 0);
            }

            // Tunnel -> SOCKS
            if (!close_conn && FD_ISSET(connections[i].tunnel_fd, &read_fds)) {
                char buffer[BUFFER_SIZE];
                ssize_t n = recv(connections[i].tunnel_fd, buffer, sizeof(buffer), 0);
                close_conn = (n <= 0 || send(connections[i].socks_fd, buffer, n, 0) <= 0);
            }

            if (close_conn) {
                DEBUG_PRINT("[RELAY] Closing connection (slot %d)\n", i);
                close_connection_pair(&connections[i]);
            }
        }
    }

    close(control_fd);
    close(tunnel_fd);
    close(socks_fd);
    return 0;
}