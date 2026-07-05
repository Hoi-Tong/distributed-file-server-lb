#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <arpa/inet.h>
#include <sys/socket.h>

#define LISTEN_PORT 8080
#define BACKEND_IP "127.0.0.1"
#define BUF_SIZE 4096
#define NUM_BACKENDS 3

// The pool of backend ports. Add/remove entries here to change the pool.
int backend_ports[NUM_BACKENDS] = {5001, 5002, 5003};

// Shared index tracking "which backend is next" for round-robin.
// Multiple threads will read/update this concurrently, so it needs
// a mutex to avoid a race condition (two threads both picking the
// same index at once).
int next_backend_index = 0;
pthread_mutex_t backend_index_lock = PTHREAD_MUTEX_INITIALIZER;

typedef struct {
    int from_fd;
    int to_fd;
} forward_args_t;

// Pick the next backend port in round-robin order, thread-safely
int get_next_backend_port() {
    pthread_mutex_lock(&backend_index_lock);
    int port = backend_ports[next_backend_index];
    next_backend_index = (next_backend_index + 1) % NUM_BACKENDS;
    pthread_mutex_unlock(&backend_index_lock);
    return port;
}

int connect_to_backend(int port) {
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) {
        perror("socket (backend)");
        return -1;
    }

    struct sockaddr_in backend_addr;
    memset(&backend_addr, 0, sizeof(backend_addr));
    backend_addr.sin_family = AF_INET;
    backend_addr.sin_port = htons(port);
    inet_pton(AF_INET, BACKEND_IP, &backend_addr.sin_addr);

    if (connect(sock, (struct sockaddr*)&backend_addr, sizeof(backend_addr)) < 0) {
        perror("connect (backend)");
        close(sock);
        return -1;
    }

    return sock;
}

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

    shutdown(args->to_fd, SHUT_WR);
    free(args);
    return NULL;
}

void* handle_client(void* arg) {
    int client_fd = *(int*)arg;
    free(arg);

    int backend_port = get_next_backend_port();
    int backend_fd = connect_to_backend(backend_port);

    if (backend_fd < 0) {
        fprintf(stderr, "Failed to connect to backend on port %d, dropping client\n", backend_port);
        close(client_fd);
        return NULL;
    }

    printf("Routing connection to backend port %d\n", backend_port);

    pthread_t client_to_backend, backend_to_client;

    forward_args_t* args1 = malloc(sizeof(forward_args_t));
    args1->from_fd = client_fd;
    args1->to_fd = backend_fd;

    forward_args_t* args2 = malloc(sizeof(forward_args_t));
    args2->from_fd = backend_fd;
    args2->to_fd = client_fd;

    pthread_create(&client_to_backend, NULL, forward_thread, args1);
    pthread_create(&backend_to_client, NULL, forward_thread, args2);

    pthread_join(client_to_backend, NULL);
    pthread_join(backend_to_client, NULL);

    close(client_fd);
    close(backend_fd);

    printf("Connection to backend port %d closed and cleaned up\n", backend_port);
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

    printf("Proxy listening on port %d, load balancing across %d backends\n",
           LISTEN_PORT, NUM_BACKENDS);
    printf("Press Ctrl+C to stop.\n");

    while (1) {
        struct sockaddr_in client_addr;
        socklen_t client_len = sizeof(client_addr);
        int client_fd = accept(listen_fd, (struct sockaddr*)&client_addr, &client_len);
        if (client_fd < 0) {
            perror("accept");
            continue;
        }

        printf("Accepted connection from %s\n", inet_ntoa(client_addr.sin_addr));

        int* client_fd_ptr = malloc(sizeof(int));
        *client_fd_ptr = client_fd;

        pthread_t tid;
        pthread_create(&tid, NULL, handle_client, client_fd_ptr);
        pthread_detach(tid);
    }

    close(listen_fd);
    return 0;
}