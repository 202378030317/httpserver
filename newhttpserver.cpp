#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <pthread.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <ctype.h>
#include <sys/sendfile.h>

#define SERVER_PORT 8080
#define MAX_PATH_LEN 1024
#define DOCUMENT_ROOT "./html_docs"
#define MAX_THREADS 100
#define BUFFER_SIZE 8192

// 线程参数结构体
typedef struct {
    int client_sock;
    struct sockaddr_in client_addr;
} thread_param_t;

// 配置结构体
typedef struct {
    int port;
    char root_dir[MAX_PATH_LEN];
    int max_threads;
    int debug;
} server_config_t;

// 全局配置
server_config_t config = {
    SERVER_PORT,          // port
    DOCUMENT_ROOT,        // root_dir
    MAX_THREADS,          // max_threads
    1                     // debug
};

// 函数声明
void *handle_client(void *arg);
int parse_request_line(int sock, char *method, char *url, int max_len);
int read_headers(int sock);
int send_response(int sock, int status, const char *status_text, const char *content_type, const char *body, size_t body_len);
int send_file(int sock, const char *path);
int is_safe_path(const char *path);
const char *get_mime_type(const char *path);
void send_error(int sock, int status, const char *message);
const char *get_status_text(int status);
int get_line(int sock, char *buf, int size);

int main(int argc, char *argv[]) {
    int server_sock;
    int opt = 1;
    struct sockaddr_in server_addr;
    pthread_t thread_id;
    pthread_attr_t attr;
    
    // 解析命令行参数
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-p") == 0 && i + 1 < argc) {
            config.port = atoi(argv[++i]);          //获取-p的端口号
        } else if (strcmp(argv[i], "-d") == 0 && i + 1 < argc) {
            strncpy(config.root_dir, argv[++i], sizeof(config.root_dir) - 1);
            config.root_dir[sizeof(config.root_dir) - 1] = '\0';
        } else if (strcmp(argv[i], "-q") == 0) {
            config.debug = 0;
        }
    }
    
    // 创建socket
    server_sock = socket(AF_INET, SOCK_STREAM, 0);
    if (server_sock < 0) {
        perror("socket creation failed");
        exit(EXIT_FAILURE);
    }
    
    // 设置SO_REUSEADDR
    if (setsockopt(server_sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt))) {
        perror("setsockopt failed");
        close(server_sock);
        exit(EXIT_FAILURE);
    }
    
    // 绑定地址
    memset(&server_addr, 0, sizeof(server_addr));
    server_addr.sin_family = AF_INET;
    server_addr.sin_addr.s_addr = INADDR_ANY;
    server_addr.sin_port = htons(config.port);
    
    if (bind(server_sock, (struct sockaddr *)&server_addr, sizeof(server_addr)) < 0) {
        perror("bind failed");
        close(server_sock);
        exit(EXIT_FAILURE);
    }
    
    // 监听
    if (listen(server_sock, 128) < 0) {
        perror("listen failed");
        close(server_sock);
        exit(EXIT_FAILURE);
    }
    
    printf("HTTP server started on port %d\n", config.port);
    printf("Document root: %s\n", config.root_dir);
    
    // 设置线程属性（分离状态）
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    
    // 主循环
    while (1) {
        struct sockaddr_in client_addr;
        socklen_t client_len = sizeof(client_addr);
        thread_param_t *param;
        
        // 接受连接
        int client_sock = accept(server_sock, 
                                (struct sockaddr *)&client_addr, 
                                &client_len);
        if (client_sock < 0) {
            perror("accept failed");
            continue;
        }
        
        // 分配线程参数
        param =(thread_param_t *)malloc(sizeof(thread_param_t));
        if (!param) {
            close(client_sock);
            continue;
        }
        
        param->client_sock = client_sock;
        memcpy(&param->client_addr, &client_addr, sizeof(client_addr));
        
        // 创建线程
        if (pthread_create(&thread_id, &attr, handle_client, param) != 0) {
            free(param);
            close(client_sock);
            fprintf(stderr, "Failed to create thread\n");
        }
    }
    
    close(server_sock);
    pthread_attr_destroy(&attr);
    return 0;
}

// 从socket读取一行
int get_line(int sock, char *buf, int size) {
    int count = 0;
    char ch = '\0';
    int len = 0;
    
    while ((count < size - 1) && ch != '\n') {
        len = read(sock, &ch, 1);
        
        if (len == 1) {
            if (ch == '\r') {
                // 预读下一个字符，看看是否是\n
                char next_ch;
                len = recv(sock, &next_ch, 1, MSG_PEEK);
                if (len == 1 && next_ch == '\n') {
                    read(sock, &ch, 1); // 消耗掉\n
                }
                ch = '\n';
            }
            buf[count] = ch;
            count++;
        } else if (len == -1) {
            if (errno == EINTR) continue;
            return -1;
        } else {
            return 0; // 连接关闭
        }
    }
    
    if (count > 0 && buf[count-1] == '\n') {
        buf[count-1] = '\0'; // 去掉换行符
        if (count > 1 && buf[count-2] == '\r') {
            buf[count-2] = '\0'; // 去掉回车符
        }
    } else if (count < size) {
        buf[count] = '\0';
    } else {
        buf[size-1] = '\0';
    }
    
    return count;
}

// 解析请求行
int parse_request_line(int sock, char *method, char *url, int max_len) {
    char buf[BUFFER_SIZE];
    int len = get_line(sock, buf, sizeof(buf));
    
    if (len <= 0) {
        return -1;
    }
    
    // 解析方法
    char *p = buf;
    char *end = buf + len;
    int i = 0;
    
    // 读取方法
    while (p < end && !isspace(*p) && i < 15) {
        method[i++] = *p++;
    }
    method[i] = '\0';
    
    // 跳过空白
    while (p < end && isspace(*p)) p++;
    
    // 读取URL
    i = 0;
    while (p < end && !isspace(*p) && i < max_len - 1) {
        url[i++] = *p++;
    }
    url[i] = '\0';
    
    return len;
}

// 读取并丢弃剩余的HTTP头部
int read_headers(int sock) {
    char buf[BUFFER_SIZE];
    int len;
    
    while ((len = get_line(sock, buf, sizeof(buf))) > 0) {
        if (strlen(buf) == 0) {
            break; // 空行表示头部结束
        }
    }
    
    return len;
}

void *handle_client(void *arg) {
    thread_param_t *param = (thread_param_t *)arg;
    int client_sock = param->client_sock;
    char method[16], url[MAX_PATH_LEN], path[MAX_PATH_LEN * 2];
    struct stat st;
    char client_ip[INET_ADDRSTRLEN];
    const char *url_ptr;
    char *query;
    size_t path_len;
    int snprintf_result;
    
    // 解析请求行
    if (parse_request_line(client_sock, method, url, sizeof(url)) <= 0) {
        send_error(client_sock, 400, "Bad Request");
        goto cleanup;
    }
    
    // 记录请求
    if (config.debug) {
        inet_ntop(AF_INET, &param->client_addr.sin_addr, 
                  client_ip, sizeof(client_ip));
        printf("%s - \"%s %s\" - ", client_ip, method, url);
    }
    
    // 只支持GET方法
    if (strcasecmp(method, "GET") != 0) {
        read_headers(client_sock);  // 跳过剩余头部
        send_error(client_sock, 501, "Method Not Implemented");
        goto cleanup;
    }
    
    // 安全检查
    if (!is_safe_path(url)) {
        send_error(client_sock, 403, "Forbidden");
        goto cleanup;
    }
    
    // 去掉查询参数
    query = strchr(url, '?');
    if (query) *query = '\0';
    
    // 如果URL以/开头，去掉开头的/
    url_ptr = url;
    while (*url_ptr == '/') url_ptr++;
    
    // 构造完整路径
    snprintf_result = snprintf(path, sizeof(path), "%s/%s", config.root_dir, url_ptr);
    if (snprintf_result < 0 || (size_t)snprintf_result >= sizeof(path)) {
        send_error(client_sock, 414, "Request-URI Too Long");
        goto cleanup;
    }
    
    // 检查文件是否存在
    if (stat(path, &st) < 0) {
        if (errno == ENOENT) {
            send_error(client_sock, 404, "Not Found");
        } else {
            send_error(client_sock, 500, "Internal Server Error");
        }
        goto cleanup;
    }
    
    // 如果是目录，添加index.html
    if (S_ISDIR(st.st_mode)) {
        path_len = strlen(path);
        if (path_len + 11 < sizeof(path)) {  // "/index.html" + null
            if (path[path_len - 1] != '/') {
                strcat(path, "/");
            }
            strcat(path, "index.html");
            
            if (stat(path, &st) < 0 || !S_ISREG(st.st_mode)) {
                // 没有index.html，可以发送目录列表或403
                send_error(client_sock, 403, "Directory listing not allowed");
                goto cleanup;
            }
        } else {
            send_error(client_sock, 414, "Request-URI Too Long");
            goto cleanup;
        }
    }
    
    // 检查是否是普通文件
    if (!S_ISREG(st.st_mode)) {
        send_error(client_sock, 403, "Forbidden");
        goto cleanup;
    }
    
    // 检查读取权限
    if (access(path, R_OK) < 0) {
        send_error(client_sock, 403, "Forbidden");
        goto cleanup;
    }
    
    // 跳过剩余头部
    read_headers(client_sock);
    
    // 发送文件
    if (send_file(client_sock, path) >= 0 && config.debug) {
        printf("200 OK\n");
    } else if (config.debug) {
        printf("500 Internal Server Error\n");
    }
    
cleanup:
    close(client_sock);
    free(param);
    return NULL;
}

int send_file(int sock, const char *path) {
    int fd;
    struct stat st;
    char header[BUFFER_SIZE];
    time_t now = time(NULL);
    struct tm *tm_info;
    char date_buf[64], last_modified[64];
    
    // 获取文件信息
    if (stat(path, &st) < 0) {
        return -1;
    }
    
    // 获取MIME类型
    const char *mime_type = get_mime_type(path);
    
    // 格式化时间
    tm_info = gmtime(&now);
    if (tm_info) {
        strftime(date_buf, sizeof(date_buf), "%a, %d %b %Y %H:%M:%S GMT", tm_info);
    } else {
        strcpy(date_buf, "Thu, 01 Jan 1970 00:00:00 GMT");
    }
    
    tm_info = gmtime(&st.st_mtime);
    if (tm_info) {
        strftime(last_modified, sizeof(last_modified), 
                 "%a, %d %b %Y %H:%M:%S GMT", tm_info);
    } else {
        strcpy(last_modified, "Thu, 01 Jan 1970 00:00:00 GMT");
    }
    
    // 构建HTTP头部
    int header_len = snprintf(header, sizeof(header),
        "HTTP/1.1 200 OK\r\n"
        "Date: %s\r\n"
        "Server: SimpleHTTPServer\r\n"
        "Last-Modified: %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %ld\r\n"
        "Connection: close\r\n"
        "\r\n",
        date_buf, last_modified, mime_type, st.st_size);
    
    // 检查头部是否过长
    if (header_len < 0 || (size_t)header_len >= sizeof(header)) {
        return -1;
    }
    
    // 发送头部
    if (send(sock, header, header_len, 0) != header_len) {
        return -1;
    }
    
    // 发送文件内容（使用sendfile提高效率）
    fd = open(path, O_RDONLY);
    if (fd < 0) {
        return -1;
    }
    
    off_t offset = 0;
    ssize_t sent;
    while (offset < st.st_size) {
        sent = sendfile(sock, fd, &offset, st.st_size - offset);
        if (sent < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return -1;
        }
    }
    
    close(fd);
    return 0;
}

int is_safe_path(const char *path) {
    // 检查路径遍历
    if (strstr(path, "..") != NULL) {
        return 0;
    }
    
    // 检查空路径
    if (strlen(path) == 0) {
        return 0;
    }
    
    // 检查是否包含控制字符
    for (const char *p = path; *p; p++) {
        if (*p < 32 || *p == 127) { // 控制字符或DEL
            return 0;
        }
    }
    
    return 1;
}

const char *get_mime_type(const char *path) {
    const char *ext = strrchr(path, '.');
    if (!ext) return "application/octet-stream";
    
    // 常见MIME类型映射
    static struct {
        const char *ext;
        const char *mime;
    } mime_map[] = {
        {".html", "text/html; charset=utf-8"},
        {".htm", "text/html; charset=utf-8"},
        {".css", "text/css"},
        {".js", "application/javascript"},
        {".json", "application/json"},
        {".xml", "application/xml"},
        {".txt", "text/plain; charset=utf-8"},
        {".jpg", "image/jpeg"},
        {".jpeg", "image/jpeg"},
        {".png", "image/png"},
        {".gif", "image/gif"},
        {".svg", "image/svg+xml"},
        {".ico", "image/x-icon"},
        {".pdf", "application/pdf"},
        {".zip", "application/zip"},
        {".gz", "application/gzip"},
        {".tar", "application/x-tar"},
        {NULL, "application/octet-stream"}
    };
    
    for (int i = 0; mime_map[i].ext; i++) {
        if (strcasecmp(ext, mime_map[i].ext) == 0) {
            return mime_map[i].mime;
        }
    }
    
    return "application/octet-stream";
}

const char *get_status_text(int status) {
    static struct {
        int code;
        const char *text;
    } status_map[] = {
        {200, "OK"},
        {400, "Bad Request"},
        {403, "Forbidden"},
        {404, "Not Found"},
        {414, "Request-URI Too Long"},
        {500, "Internal Server Error"},
        {501, "Not Implemented"},
        {0, NULL}
    };
    
    for (int i = 0; status_map[i].code; i++) {
        if (status_map[i].code == status) {
            return status_map[i].text;
        }
    }
    
    return "Unknown";
}

void send_error(int sock, int status, const char *message) {
    const char *status_text = get_status_text(status);
    
    if (config.debug) {
        printf("%d %s\n", status, status_text);
    }
    
    char body[BUFFER_SIZE];
    int body_len = snprintf(body, sizeof(body),
        "<!DOCTYPE html>\n"
        "<html>\n"
        "<head>\n"
        "<title>%d %s</title>\n"
        "<meta charset=\"utf-8\">\n"
        "</head>\n"
        "<body>\n"
        "<h1>%d %s</h1>\n"
        "<p>%s</p>\n"
        "<hr>\n"
        "<address>SimpleHTTPServer</address>\n"
        "</body>\n"
        "</html>\n",
        status, status_text, status, status_text, message);
    
    if (body_len < 0 || (size_t)body_len >= sizeof(body)) {
        body_len = sizeof(body) - 1;
        body[body_len] = '\0';
    }
    
    send_response(sock, status, status_text, "text/html; charset=utf-8", body, body_len);
}

int send_response(int sock, int status, const char *status_text,const char *content_type, const char *body, size_t body_len) {
    char header[BUFFER_SIZE];
    time_t now = time(NULL);
    struct tm *tm_info = gmtime(&now);
    char date_buf[64];
    
    if (!status_text) {
        status_text = get_status_text(status);
    }
    
    if (tm_info) {
        strftime(date_buf, sizeof(date_buf), "%a, %d %b %Y %H:%M:%S GMT", tm_info);
    } else {
        strcpy(date_buf, "Thu, 01 Jan 1970 00:00:00 GMT");
    }
    
    int header_len = snprintf(header, sizeof(header),
        "HTTP/1.1 %d %s\r\n"
        "Date: %s\r\n"
        "Server: SimpleHTTPServer\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %zu\r\n"
        "Connection: close\r\n"
        "\r\n",
        status, status_text, date_buf, content_type, body_len);
    
    if (header_len < 0 || (size_t)header_len >= sizeof(header)) {
        return -1;
    }
    
    // 发送头部
    ssize_t sent = send(sock, header, header_len, 0);
    if (sent != header_len) {
        return -1;
    }
    
    // 发送正文
    if (body_len > 0) {
        sent = send(sock, body, body_len, 0);
        if (sent != (ssize_t)body_len) {
            return -1;
        }
    }
    
    return 0;
}