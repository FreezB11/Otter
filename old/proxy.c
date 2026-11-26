///@file: proxy.c
#define _POSIX_C_SOURCE 200112L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <strings.h>
#include <netdb.h>
#include <sys/select.h>
#include <pthread.h>


#define PORT 8080
#define BUFFER 4096*4
#define MAX_HEADERS 50

typedef struct{
    char method[16];
    char url[2048];
    char version[16];
    char host[256];
    int port;
    char path[2048];
    char headers[MAX_HEADERS][2][256];
    int header_count;
}HttpRequest;

ssize_t read_http_headers(int fd, char* buf, int maxlen){
    ssize_t total = 0;
    while(total < maxlen - 1){
        ssize_t n = recv(fd, buf + total, 1, 0);
        if(n <= 0) return n;
        total += n;
        buf[total] = '\0';
        
        if(total >= 0 && strcmp(buf + total - 4, "\r\n\r\n") == 0)
            break;
    }
    return total;
}

int parseREQ(const char *raw, HttpRequest *req){
    memset(req, 0, sizeof(HttpRequest));
    req->port = 80; // default;
    char raw_copy[BUFFER];
    strncpy(raw_copy, raw, BUFFER - 1);

    char *line_end = strstr(raw_copy, "\r\n");
    if(!line_end) return -1;
    *line_end = '\0';

    if(sscanf(raw_copy, "%15s %2047s %15s", req->method, req->url, req->version) != 3)
        return -1;

    if(strncmp(req->url, "http://", 7) == 0){
        char *host_start = req->url + 7;
        char *slash = strchr(host_start, '/');
        char *colon;

        if(slash){
            strncpy(req->path, slash, sizeof(req->path) - 1);
            *slash = '\0';
        }else{
            strcpy(req->path, "/");
        }

        colon = strchr(host_start, ':');
        if(colon){
            req->port = atoi(colon + 1);
            *colon = '\0';
        }

        strncpy(req->host, host_start, sizeof(req->host) - 1);
    }else if(strcmp(req->method, "CONNECT") == 0){
        char *colon = strchr(req->url, ':');
        if(colon){
            req->port = atoi(colon + 1);
            *colon = '\0';
        }
        strncpy(req->host, req->url, sizeof(req->host) - 1);
        req->port = req->port ? req->port : 443;
    }else{
        strncpy(req->path, req->url, sizeof(req->path) - 1);
    }

    char *ptr = line_end + 2;
    while(req->header_count < MAX_HEADERS){
        char *end = strstr(ptr, "\r\n");
        if(!end || end == ptr) break;
        *end = '\0';

        char *colon = strchr(ptr, ':');
        if (colon) {
            *colon = '\0';
            strncpy(req->headers[req->header_count][0], ptr, 255);
            // skip leading space after colon
            char *val = colon + 1;
            while (*val == ' ') val++;
            strncpy(req->headers[req->header_count][1], val, 255);

            // Extract Host header if we didn't get host from URL
            if (strcasecmp(req->headers[req->header_count][0], "host") == 0
                && req->host[0] == '\0') {
                strncpy(req->host, req->headers[req->header_count][1], 255);
            }
            req->header_count++;
        }
        ptr = end + 2;
    }
    return 0;
}

void print_request(const HttpRequest *req) {
    printf("=== Parsed HTTP Request ===\n");
    printf("Method  : %s\n", req->method);
    printf("Host    : %s\n", req->host);
    printf("Port    : %d\n", req->port);
    printf("Path    : %s\n", req->path);
    printf("Version : %s\n", req->version);
    printf("Headers : %d\n", req->header_count);
    for (int i = 0; i < req->header_count; i++)
        printf("  [%s]: %s\n", req->headers[i][0], req->headers[i][1]);
    printf("===========================\n");
}

int connect_to_host(const char *host, int port) {
    struct addrinfo hints, *res, *p;
    char port_str[8];
    int fd = -1;

    memset(&hints, 0, sizeof(hints));
    hints.ai_family   = AF_UNSPEC;     // allow IPv4 or IPv6
    hints.ai_socktype = SOCK_STREAM;

    snprintf(port_str, sizeof(port_str), "%d", port);

    // getaddrinfo does DNS resolution for us
    int status = getaddrinfo(host, port_str, &hints, &res);
    if (status != 0) {
        fprintf(stderr, "[dns] Failed to resolve %s: %s\n", host, gai_strerror(status));
        return -1;
    }

    // Try each result until one connects
    for (p = res; p != NULL; p = p->ai_next) {
        fd = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (fd < 0) continue;

        if (connect(fd, p->ai_addr, p->ai_addrlen) == 0)
            break; // connected!

        close(fd);
        fd = -1;
    }

    freeaddrinfo(res);
    return fd;
}

// Forward all bytes from src to dst until src closes
// Returns total bytes forwarded
ssize_t relay(int src, int dst) {
    char buf[BUFFER];
    ssize_t total = 0, n;
    while ((n = recv(src, buf, sizeof(buf), 0)) > 0) {
        ssize_t sent = 0;
        while (sent < n) {
            ssize_t s = send(dst, buf + sent, n - sent, 0);
            if (s <= 0) return total;
            sent += s;
        }
        total += n;
    }
    return total;
}

// Rewrite request line from absolute URL to relative path
// "GET http://example.com/page HTTP/1.1" → "GET /page HTTP/1.1"
// void rewrite_request(const char *original, char *rewritten, int maxlen,
//                      const HttpRequest *req) {
//     // Build new request line
//     int written = snprintf(rewritten, maxlen, "%s %s %s\r\n",
//                            req->method,
//                            req->path[0] ? req->path : "/",
//                            req->version);

//     // Copy headers, skip Proxy-Connection header (not meant for origin)
//     const char *ptr = strstr(original, "\r\n") + 2;
//     while (ptr && written < maxlen - 4) {
//         const char *end = strstr(ptr, "\r\n");
//         if (!end || end == ptr) break;

//         int len = end - ptr;
//         char header_line[512];
//         snprintf(header_line, sizeof(header_line), "%.*s", len, ptr);

//         // Drop proxy-specific headers
//         if (strncasecmp(header_line, "Proxy-Connection:", 17) != 0 &&
//             strncasecmp(header_line, "Proxy-Authorization:", 20) != 0) {
//             written += snprintf(rewritten + written, maxlen - written,
//                                 "%.*s\r\n", len, ptr);
//         }
//         ptr = end + 2;
//     }
//     // Append blank line to end headers
//     strncat(rewritten, "\r\n", maxlen - strlen(rewritten) - 1);
// }
void rewrite_request(const char *original, char *rewritten, int maxlen,
                     const HttpRequest *req) {

    // Request line
    int written = snprintf(rewritten, maxlen, "%s %s %s\r\n",
                           req->method,
                           req->path[0] ? req->path : "/",
                           "HTTP/1.1");   // force 1.1

    // Always set correct Host
    written += snprintf(rewritten + written, maxlen - written,
                        "Host: %s\r\n", req->host);

    // Minimal safe headers
    written += snprintf(rewritten + written, maxlen - written,
                        "User-Agent: curl/8.0\r\n"
                        "Accept: */*\r\n"
                        "Connection: close\r\n");

    // End headers
    strncat(rewritten, "\r\n", maxlen - strlen(rewritten) - 1);
}

void handle_client(int client_fd) {
    char raw[BUFFER];
    char rewritten[BUFFER];
    HttpRequest req;

    ssize_t n = read_http_headers(client_fd, raw, sizeof(raw));
    if (n <= 0) return;

    if (parseREQ(raw, &req) < 0) {
        fprintf(stderr, "[parse] Failed to parse request\n");
        return;
    }

    printf("[req] %s %s (host: %s port: %d)\n",
           req.method, req.path, req.host, req.port);

    // Connect to the destination server
    int server_fd = connect_to_host(req.host, req.port);
    if (server_fd < 0) {
        const char *err = "HTTP/1.1 502 Bad Gateway\r\n\r\nCould not connect to host";
        send(client_fd, err, strlen(err), 0);
        return;
    }

    printf("[fwd] Connected to %s:%d\n", req.host, req.port);

    // Rewrite request (absolute URL → relative path) and forward
    rewrite_request(raw, rewritten, sizeof(rewritten), &req);
    send(server_fd, rewritten, strlen(rewritten), 0);

    // Relay response back to client
    ssize_t bytes = relay(server_fd, client_fd);
    printf("[res] Relayed %zd bytes back to client\n", bytes);

    close(server_fd);
}

int main() {
    int server_fd, client_fd;
    struct sockaddr_in addr;
    socklen_t addrlen = sizeof(addr);
    int opt = 1;

    server_fd = socket(AF_INET, SOCK_STREAM, 0);
    setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port        = htons(PORT);

    bind(server_fd, (struct sockaddr*)&addr, sizeof(addr));
    listen(server_fd, 10);
    printf("[proxy] Listening on port %d\n", PORT);

    while (1) {
        client_fd = accept(server_fd, (struct sockaddr*)&addr, &addrlen);
        if (client_fd < 0) continue;
        handle_client(client_fd);
        close(client_fd);
    }

    close(server_fd);
    return 0;
}