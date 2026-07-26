#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <time.h>
#include <fcntl.h>
#include <errno.h>
#include <stdarg.h>
#include <netdb.h>
#include <sys/time.h>
#include <sys/select.h>
#include <arpa/inet.h>
#include <sys/socket.h>

#define LISTEN_PORT 8080
#define BUF_SIZE 4096
#define NUM_BACKENDS 3
#define HEALTH_CHECK_INTERVAL_SEC 3
#define HEALTH_CHECK_TIMEOUT_SEC 2
#define MAX_HOST_LEN 256
#define METRICS_PORT 9090


// Backend host/port pairs, loaded from environment variables at startup
// (e.g. BACKEND_1=fileserver-a:5000). This replaces the old hardcoded
// 127.0.0.1 + port array, since inside Docker each backend is a separate
// container reachable only by its service name (DNS), not localhost.
char backend_hosts[NUM_BACKENDS][MAX_HOST_LEN];
int backend_ports[NUM_BACKENDS];

// 1 = alive, 0 = dead. Shared across threads, protected by health_lock.
int backend_alive[NUM_BACKENDS];
pthread_mutex_t health_lock = PTHREAD_MUTEX_INITIALIZER;
long request_count[NUM_BACKENDS] = {0};
pthread_mutex_t metrics_lock = PTHREAD_MUTEX_INITIALIZER;

int next_backend_index = 0;
pthread_mutex_t backend_index_lock = PTHREAD_MUTEX_INITIALIZER;

typedef struct {
    int from_fd;
    int to_fd;
} forward_args_t;

// Simple timestamped logging
void log_msg(const char* fmt, ...) {
    time_t now = time(NULL);
    struct tm* t = localtime(&now);
    char timebuf[32];
    strftime(timebuf, sizeof(timebuf), "%H:%M:%S", t);

    printf("[%s] ", timebuf);

    va_list args;
    va_start(args, fmt);
    vprintf(fmt, args);
    va_end(args);

    printf("\n");
    fflush(stdout);
}

// Reads BACKEND_1, BACKEND_2, BACKEND_3 env vars, each formatted as
// "host:port" (e.g. "fileserver-a:5000"), and populates the backend arrays.
void load_backends_from_env() {
    const char* env_names[NUM_BACKENDS] = {"BACKEND_1", "BACKEND_2", "BACKEND_3"};

    for (int i = 0; i < NUM_BACKENDS; i++) {
        const char* val = getenv(env_names[i]);
        if (!val) {
            fprintf(stderr, "Missing required env var %s (expected format host:port)\n", env_names[i]);
            exit(1);
        }

        char* colon = strchr(val, ':');
        if (!colon) {
            fprintf(stderr, "Invalid format for %s='%s', expected host:port\n", env_names[i], val);
            exit(1);
        }

        size_t host_len = colon - val;
        if (host_len >= MAX_HOST_LEN) {
            fprintf(stderr, "Host too long in %s\n", env_names[i]);
            exit(1);
        }

        strncpy(backend_hosts[i], val, host_len);
        backend_hosts[i][host_len] = '\0';
        backend_ports[i] = atoi(colon + 1);

        backend_alive[i] = 1;  // assume alive at startup; health checker corrects this quickly

        log_msg("Loaded backend %d: %s:%d", i + 1, backend_hosts[i], backend_ports[i]);
    }
}

// Connects to host:port with a timeout, using getaddrinfo so Docker service
// names (DNS) resolve correctly, not just raw IPs.
int connect_with_timeout(const char* host, int port, int timeout_sec) {
    struct addrinfo hints, *res;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%d", port);

    if (getaddrinfo(host, port_str, &hints, &res) != 0) {
        return -1;
    }

    int sock = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (sock < 0) {
        freeaddrinfo(res);
        return -1;
    }

    // Non-blocking connect so we can enforce our own timeout via select()
    int flags = fcntl(sock, F_GETFL, 0);
    fcntl(sock, F_SETFL, flags | O_NONBLOCK);

    int conn_res = connect(sock, res->ai_addr, res->ai_addrlen);
    freeaddrinfo(res);

    if (conn_res < 0 && errno != EINPROGRESS) {
        close(sock);
        return -1;
    }

    fd_set fdset;
    FD_ZERO(&fdset);
    FD_SET(sock, &fdset);
    struct timeval tv;
    tv.tv_sec = timeout_sec;
    tv.tv_usec = 0;

    int sel = select(sock + 1, NULL, &fdset, NULL, &tv);
    if (sel <= 0) {
        close(sock);
        return -1;
    }

    int so_error;
    socklen_t len = sizeof(so_error);
    getsockopt(sock, SOL_SOCKET, SO_ERROR, &so_error, &len);
    if (so_error != 0) {
        close(sock);
        return -1;
    }

    fcntl(sock, F_SETFL, flags);  // restore blocking mode for normal use
    return sock;
}

// Sends a raw HTTP GET /health and checks for "200" in the response
int check_backend_health(const char* host, int port) {
    int sock = connect_with_timeout(host, port, HEALTH_CHECK_TIMEOUT_SEC);
    if (sock < 0) {
        return 0;
    }

    char request[256];
    snprintf(request, sizeof(request),
             "GET /health HTTP/1.1\r\nHost: %s\r\nConnection: close\r\n\r\n", host);
    write(sock, request, strlen(request));

    char response[512];
    ssize_t n = read(sock, response, sizeof(response) - 1);
    close(sock);

    if (n <= 0) {
        return 0;
    }
    response[n] = '\0';

    return (strstr(response, "200") != NULL) ? 1 : 0;
}

void* health_checker_thread(void* arg) {
    (void)arg;
    while (1) {
        for (int i = 0; i < NUM_BACKENDS; i++) {
            int alive = check_backend_health(backend_hosts[i], backend_ports[i]);

            pthread_mutex_lock(&health_lock);
            int was_alive = backend_alive[i];
            backend_alive[i] = alive;
            pthread_mutex_unlock(&health_lock);

            if (alive && !was_alive) {
                log_msg("Backend %s:%d is now HEALTHY (recovered)", backend_hosts[i], backend_ports[i]);
            } else if (!alive && was_alive) {
                log_msg("Backend %s:%d is now UNHEALTHY (marking dead)", backend_hosts[i], backend_ports[i]);
            }
        }
        sleep(HEALTH_CHECK_INTERVAL_SEC);
    }
    return NULL;
}


// Builds the full Prometheus-format metrics text into the given buffer.
void build_metrics_text(char* buf, size_t buf_size) {
    int offset = 0;

    offset += snprintf(buf + offset, buf_size - offset,
        "# HELP backend_health Whether backend is healthy (1) or not (0)\n"
        "# TYPE backend_health gauge\n");

    for (int i = 0; i < NUM_BACKENDS; i++) {
        pthread_mutex_lock(&health_lock);
        int alive = backend_alive[i];
        pthread_mutex_unlock(&health_lock);

        offset += snprintf(buf + offset, buf_size - offset,
            "backend_health{backend=\"%s:%d\"} %d\n",
            backend_hosts[i], backend_ports[i], alive);
    }

    offset += snprintf(buf + offset, buf_size - offset,
        "\n# HELP proxy_requests_total Total requests routed by the proxy\n"
        "# TYPE proxy_requests_total counter\n");

    for (int i = 0; i < NUM_BACKENDS; i++) {
        pthread_mutex_lock(&metrics_lock);
        long count = request_count[i];
        pthread_mutex_unlock(&metrics_lock);

        offset += snprintf(buf + offset, buf_size - offset,
            "proxy_requests_total{backend=\"%s:%d\"} %ld\n",
            backend_hosts[i], backend_ports[i], count);
    }
}

// Runs a tiny dedicated HTTP server on METRICS_PORT, just for /metrics.
// Separate from the main proxy since the main proxy is a raw TCP
// forwarder and doesn't parse HTTP itself.
void* metrics_server_thread(void* arg) {
    (void)arg;

    int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    int opt = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(METRICS_PORT);

    bind(listen_fd, (struct sockaddr*)&addr, sizeof(addr));
    listen(listen_fd, 10);

    log_msg("Metrics endpoint listening on port %d (/metrics)", METRICS_PORT);

    while (1) {
        int client_fd = accept(listen_fd, NULL, NULL);
        if (client_fd < 0) continue;

        // We don't bother actually parsing the request path -- this
        // endpoint only ever serves one thing, so any request gets
        // the metrics response.
        char discard[512];
        read(client_fd, discard, sizeof(discard));  // drain the request

        char metrics_body[4096];
        build_metrics_text(metrics_body, sizeof(metrics_body));

        char response[4608];
        int resp_len = snprintf(response, sizeof(response),
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: text/plain; version=0.0.4\r\n"
            "Content-Length: %zu\r\n"
            "Connection: close\r\n"
            "\r\n"
            "%s",
            strlen(metrics_body), metrics_body);

        write(client_fd, response, resp_len);
        close(client_fd);
    }

    return NULL;
}

// Returns index of next alive backend in round-robin order, or -1 if all dead
int get_next_backend_index() {
    pthread_mutex_lock(&backend_index_lock);

    for (int attempts = 0; attempts < NUM_BACKENDS; attempts++) {
        int idx = next_backend_index;
        next_backend_index = (next_backend_index + 1) % NUM_BACKENDS;

        pthread_mutex_lock(&health_lock);
        int alive = backend_alive[idx];
        pthread_mutex_unlock(&health_lock);

        if (alive) {
            pthread_mutex_unlock(&backend_index_lock);
            return idx;
        }
    }

    pthread_mutex_unlock(&backend_index_lock);
    return -1;
}

int connect_to_backend(const char* host, int port) {
    // Reuse the same timeout-connect logic for actual client routing too,
    // just with a slightly longer timeout tolerance implied by reusing
    // HEALTH_CHECK_TIMEOUT_SEC (fine for this project's scale)
    return connect_with_timeout(host, port, HEALTH_CHECK_TIMEOUT_SEC);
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

    int idx = get_next_backend_index();
    if (idx == -1) {
        log_msg("All backends are DOWN, rejecting client connection");
        close(client_fd);
        return NULL;
    }

    const char* host = backend_hosts[idx];
    int port = backend_ports[idx];

    int backend_fd = connect_to_backend(host, port);
    if (backend_fd < 0) {
        log_msg("Failed to connect to backend %s:%d, dropping client", host, port);
        close(client_fd);
        return NULL;
    }

    log_msg("Routing connection to backend %s:%d", host, port);

    pthread_mutex_lock(&metrics_lock);
    request_count[idx]++;
    pthread_mutex_unlock(&metrics_lock);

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

    log_msg("Connection to backend %s:%d closed and cleaned up", host, port);
    return NULL;
}

int main() {
    load_backends_from_env();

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

    pthread_t health_tid;
    pthread_create(&health_tid, NULL, health_checker_thread, NULL);
    pthread_detach(health_tid);
    
    pthread_t metrics_tid;
    pthread_create(&metrics_tid, NULL, metrics_server_thread, NULL);
    pthread_detach(metrics_tid);

    log_msg("Proxy listening on port %d, load balancing across %d backends", LISTEN_PORT, NUM_BACKENDS);
    log_msg("Health checks running every %d seconds", HEALTH_CHECK_INTERVAL_SEC);
    printf("Press Ctrl+C to stop.\n");

    while (1) {
        struct sockaddr_in client_addr;
        socklen_t client_len = sizeof(client_addr);
        int client_fd = accept(listen_fd, (struct sockaddr*)&client_addr, &client_len);
        if (client_fd < 0) {
            perror("accept");
            continue;
        }

        log_msg("Accepted connection from %s", inet_ntoa(client_addr.sin_addr));

        int* client_fd_ptr = malloc(sizeof(int));
        *client_fd_ptr = client_fd;

        pthread_t tid;
        pthread_create(&tid, NULL, handle_client, client_fd_ptr);
        pthread_detach(tid);
    }

    close(listen_fd);
    return 0;
}