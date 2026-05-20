# Liso - HTTP/1.1 Web Server

基于 BSD Socket API 实现的并发 HTTP/1.1 Web 服务器，支持 GET/HEAD/POST 请求处理、HTTP 管道化、多客户端并发及 CGI 动态内容生成。

## 项目背景

本项目为**计算机网络**课程设计，遵循 RFC 2616 (HTTP/1.1) 标准，使用 C 语言在 Linux 环境下开发。项目分阶段实现了从简单 Echo 服务器到完整 HTTP/1.1 Web 服务器的全部功能。

## 功能特性

### 基本功能
- **HTTP 方法支持**：GET、HEAD、POST 三种请求方法
- **持久连接**：支持 HTTP/1.1 Keep-Alive，复用 TCP 连接处理多次请求
- **HTTP 管道化**（Pipelining）：按序处理同一 TCP 连接上的多个请求，支持最多 20+ 条管道化请求
- **错误处理**：完备的 HTTP 错误响应（400、404、501、505）
- **日志系统**：Apache 格式的 Access Log 与 Error Log

### 高级功能（选做）
- **多客户端并发**：基于 `select()` 的 I/O 多路复用，支持最多 1024 个并发客户端，单个客户端异常不影响其他连接
- **CGI 支持**：遵循 RFC 3875 (CGI/1.1)，支持动态内容生成，含登录页面示例

## 技术架构

```
┌─────────────────────────────────────────────┐
│                  main                        │
│          (初始化 + 事件循环)                   │
├─────────────────────────────────────────────┤
│  连接管理           请求解析                  │
│  (select 多路复用)   (Lex/Yacc 语法分析)       │
├─────────────────────────────────────────────┤
│  请求处理           响应生成                  │
│  (GET/HEAD/POST)    (静态文件 + CGI)          │
├─────────────────────────────────────────────┤
│  日志模块                                     │
│  (Access Log + Error Log)                   │
└─────────────────────────────────────────────┘
```

- **连接管理**：使用 `select()` 实现单线程并发，所有套接字设为非阻塞模式
- **协议解析**：Flex 词法分析 + Yacc/Bison 语法分析，自动生成解析器代码
- **请求处理**：环形缓冲区接收数据，支持分片读取和请求边界识别

## 项目结构

```
.
├── src/                    # 源代码
│   ├── echo_server.c       # 服务器主程序（连接管理、事件循环、CGI、日志）
│   ├── echo_client.c       # 测试客户端
│   ├── example.c           # 示例代码
│   ├── parse.c             # HTTP 请求处理（静态文件、响应生成）
│   ├── lexer.l             # Flex 词法规则
│   └── parser.y            # Yacc 语法规则
├── include/
│   └── parse.h             # 头文件（数据结构与函数声明）
├── cgi-bin/                # CGI 脚本目录
│   ├── login.py            # 登录页面示例（CGI 动态响应用户名/密码）
│   ├── cgi_script.py       # CGI 示例脚本
│   ├── cgi_example.c       # CGI 示例程序
│   └── cgi_dumper.py       # CGI 环境变量调试脚本
├── static_site/            # 静态网站资源
│   ├── index.html          # 默认首页
│   ├── login.html          # 登录页面
│   ├── style.css           # 样式表
│   └── images/             # 图片资源
├── samples/                # HTTP 请求样本（用于测试）
├── Makefile                # 构建配置
├── Dockerfile              # Docker 环境配置
└── .gitignore
```

## 构建与运行

### 环境要求

- **操作系统**：Linux
- **编译工具**：GCC、GNU Make
- **依赖**：Flex、Bison/Yacc

### 构建

```bash
# 安装依赖（Ubuntu/Debian）
sudo apt-get install gcc flex bison build-essential

# 编译
make
```

编译生成以下可执行文件：
- `liso_server` — HTTP Web 服务器
- `echo_client` — 测试客户端

### 运行

```bash
# 启动服务器（默认监听 0.0.0.0:8000 或配置的端口）
./liso_server

# 测试客户端
./echo_client <server_ip> <port>
```

### Docker 部署

```bash
docker build -t liso-server .
docker run -p 8000:8000 liso-server
```

## 测试

### 手动测试
```bash
# GET 请求
curl -v http://localhost:8000/

# HEAD 请求
curl -I http://localhost:8000/

# POST 请求
curl -X POST -d "data" http://localhost:8000/

# 管道化测试
cat samples/request_pipeline | nc localhost 8000

# CGI 测试
curl "http://localhost:8000/cgi/login.py?username=test&password=123"
```

### 压力测试
```bash
# 使用 ApacheBench
ab -n 1000 -c 100 http://localhost:8000/

# 使用 Siege
siege -c 50 -t 30s http://localhost:8000/
```

### 提供的测试样本
`samples/` 目录下包含以下请求样本文件，可直接使用 netcat 进行测试：
- `request_get` — GET 请求示例
- `request_head` — HEAD 请求示例
- `request_post` — POST 请求示例
- `request_pipeline` — 管道化请求示例
- `sample_request_example` — 综合请求示例
- `sample_request_realistic` — 模拟真实浏览器请求

## 设计说明

### 请求处理流程

1. `select()` 监听服务端套接字及所有客户端连接
2. 非阻塞 `accept()` 接受新连接，加入连接池
3. 环形缓冲区接收客户端数据，识别请求边界（`\r\n\r\n`）
4. Lex/Yacc 解析 HTTP 请求行和头部字段
5. 根据请求方法和 URI 路由到静态文件处理或 CGI 处理
6. 构造 HTTP 响应并通过 `send()` 返回客户端
7. 根据 `Connection` 头决定保持或关闭连接

### 错误处理策略

| 场景 | 响应码 |
|------|--------|
| 请求格式错误 | 400 Bad Request |
| 请求头超过 8192 字节 | 400 Bad Request |
| 文件/路径不存在 | 404 Not Found |
| 非 GET/HEAD/POST 方法 | 501 Not Implemented |
| HTTP 版本非 1.1 | 505 HTTP Version Not Supported |
| CGI 进程异常终止 | 500 Internal Server Error |

### CGI 支持

服务器在收到以 `/cgi/` 开头的 URI 时触发 CGI 处理：
1. `fork()` 创建子进程
2. 设置 CGI 标准环境变量（REQUEST_METHOD、CONTENT_LENGTH、QUERY_STRING 等 20+ 项）
3. 子进程 `exec` 执行 CGI 脚本
4. 父进程读取脚本输出，封装为 HTTP 响应返回客户端

## 参考文献

- [RFC 2616 - HTTP/1.1](https://www.ietf.org/rfc/rfc2616)
- [RFC 3875 - CGI/1.1](https://www.ietf.org/rfc/rfc3875)
- [RFC 2396 - URI Generic Syntax](https://www.ietf.org/rfc/rfc2396)
