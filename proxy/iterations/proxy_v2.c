#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <arpa/inet.h>
#include <sys/socket.h>

#define LISTEN_PORT 8080
#define BACKEND_IP "127.0.0.1"
#define BACKEND_PORT 5001
#define BUF_SIZE 4096

// Struct to pass both socket fds into each forwarding thread
typedef struct {
    int from_fd;
    int to_fd;
} forward_args_t;

int connect_to_backend() {
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) {
        perror("socket (backend)");
        return -1;
    }

    struct sockaddr_in backend_addr;
    memset(&backend_addr, 0, sizeof(backend_addr));
    backend_addr.sin_family = AF_INET;
    backend_addr.sin_port = htons(BACKEND_PORT);
    inet_pton(AF_INET, BACKEND_IP, &backend_addr.sin_addr);

    if (connect(sock, (struct sockaddr*)&backend_addr, sizeof(backend_addr)) < 0) {
        perror("connect (backend)");
        close(sock);
        return -1;
    }

    return sock;
}

// Runs in its own thread: copies bytes from one socket to another
// until the source closes or errors out. Then signals "done sending"
// on the destination so the other side knows no more data is coming.
void* forward_thread(void* arg) {
    forward_args_t* args = (forward_args_t*)arg;
    char buf[BUF_SIZE];
    ssize_t n;

    while ((n = read(args->from_fd, buf, BUF_SIZE)) > 0) {
        ssize_t written = 0;
        while (written < n) {
            ssize_t w = write(args->to_fd, buf + written, n - written);
            if (w <= 0) {
                free(args);
                return NULL;
            }
            written += w;
        }
    }

    // Tell the destination "no more data will arrive from this direction"
    shutdown(args->to_fd, SHUT_WR);
    free(args);
    return NULL;
}

// Handles one client connection: connects to backend, spins up
// two threads for bidirectional forwarding, waits for both to finish
void* handle_client(void* arg) {
    int client_fd = *(int*)arg;
    free(arg);

    int backend_fd = connect_to_backend();
    if (backend_fd < 0) {
        fprintf(stderr, "Failed to connect to backend, dropping client\n");
        close(client_fd);
        return NULL;
    }

    pthread_t client_to_backend, backend_to_client;

    forward_args_t* args1 = malloc(sizeof(forward_args_t));
    args1->from_fd = client_fd;
    args1->to_fd = backend_fd;

    forward_args_t* args2 = malloc(sizeof(forward_args_t));
    args2->from_fd = backend_fd;
    args2->to_fd = client_fd;

    pthread_create(&client_to_backend, NULL, forward_thread, args1);
    pthread_create(&backend_to_client, NULL, forward_thread, args2);

    // Wait for both directions to finish before cleaning up
    pthread_join(client_to_backend, NULL);
    pthread_join(backend_to_client, NULL);

    close(client_fd);
    close(backend_fd);

    printf("Connection closed and cleaned up\n");
    return NULL;
}

int main() {
    int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) {
        perror("socket (listen)");
        exit(1);
    }

    int opt = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in listen_addr;
    memset(&listen_addr, 0, sizeof(listen_addr));
    listen_addr.sin_family = AF_INET;
    listen_addr.sin_addr.s_addr = INADDR_ANY;
    listen_addr.sin_port = htons(LISTEN_PORT);

    if (bind(listen_fd, (struct sockaddr*)&listen_addr, sizeof(listen_addr)) < 0) {
        perror("bind");
        exit(1);
    }

    if (listen(listen_fd, 10) < 0) {
        perror("listen");
        exit(1);
    }

    printf("Proxy listening on port %d, forwarding to backend %s:%d\n",
           LISTEN_PORT, BACKEND_IP, BACKEND_PORT);
    printf("Press Ctrl+C to stop.\n");

    // Loop forever: accept connections one after another
    while (1) {
        struct sockaddr_in client_addr;
        socklen_t client_len = sizeof(client_addr);
        int client_fd = accept(listen_fd, (struct sockaddr*)&client_addr, &client_len);
        if (client_fd < 0) {
            perror("accept");
            continue;  // don't crash the whole proxy over one failed accept
        }

        printf("Accepted connection from %s\n", inet_ntoa(client_addr.sin_addr));

        // Hand off this client to a new thread so we can immediately
        // go back to accept()-ing the next one
        int* client_fd_ptr = malloc(sizeof(int));
        *client_fd_ptr = client_fd;

        pthread_t tid;
        pthread_create(&tid, NULL, handle_client, client_fd_ptr);
        pthread_detach(tid);  // we don't need to join it later; let it clean up itself
    }

    close(listen_fd);  // unreachable in this version, but good practice
    return 0;
}