#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/socket.h>

#define LISTEN_PORT 8080
#define BACKEND_IP "127.0.0.1"
#define BACKEND_PORT 5001
#define BUF_SIZE 4096

// Create a TCP socket connected to the backend file server
int connect_to_backend() {
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) {
        perror("socket (backend)");
        exit(1);
    }

    struct sockaddr_in backend_addr;
    memset(&backend_addr, 0, sizeof(backend_addr));
    backend_addr.sin_family = AF_INET;
    backend_addr.sin_port = htons(BACKEND_PORT);
    inet_pton(AF_INET, BACKEND_IP, &backend_addr.sin_addr);

    if (connect(sock, (struct sockaddr*)&backend_addr, sizeof(backend_addr)) < 0) {
        perror("connect (backend)");
        exit(1);
    }

    return sock;
}

// Forward bytes from one socket to another until EOF
void forward(int from_fd, int to_fd) {
    char buf[BUF_SIZE];
    ssize_t n;
    while ((n = read(from_fd, buf, BUF_SIZE)) > 0) {
        write(to_fd, buf, n);
    }
}

int main() {
    // 1. Create listening socket
    int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) {
        perror("socket (listen)");
        exit(1);
    }

    // Allow quick restart of the proxy without "address already in use" errors
    int opt = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in listen_addr;
    memset(&listen_addr, 0, sizeof(listen_addr));
    listen_addr.sin_family = AF_INET;
    listen_addr.sin_addr.s_addr = INADDR_ANY;  // listen on all interfaces
    listen_addr.sin_port = htons(LISTEN_PORT);

    if (bind(listen_fd, (struct sockaddr*)&listen_addr, sizeof(listen_addr)) < 0) {
        perror("bind");
        exit(1);
    }

    if (listen(listen_fd, 10) < 0) {  // 10 = backlog queue size
        perror("listen");
        exit(1);
    }

    printf("Proxy listening on port %d, forwarding to backend %s:%d\n",
           LISTEN_PORT, BACKEND_IP, BACKEND_PORT);

    // 2. Accept ONE client connection (we'll loop this later)
    struct sockaddr_in client_addr;
    socklen_t client_len = sizeof(client_addr);
    int client_fd = accept(listen_fd, (struct sockaddr*)&client_addr, &client_len);
    if (client_fd < 0) {
        perror("accept");
        exit(1);
    }
    printf("Accepted connection from %s\n", inet_ntoa(client_addr.sin_addr));

    // 3. Connect to the backend
    int backend_fd = connect_to_backend();
    printf("Connected to backend\n");

    // 4. Forward client -> backend (this is simplistic: it only handles
    //    one direction fully before doing the other, which we'll fix
    //    with threads/select in the next version)
    forward(client_fd, backend_fd);
    shutdown(backend_fd, SHUT_WR);  // tell backend "no more data coming"

    forward(backend_fd, client_fd);

    close(client_fd);
    close(backend_fd);
    close(listen_fd);

    return 0;
}