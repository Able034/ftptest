# Mini FTP 实验 (C)

用 C 实现的简易 FTP 风格客户端/服务器，纯文本命令协议。服务器访问范围被限制在根目录内，且需先通过 Linux 系统账户认证。

## 文件
- `server.c`：多线程服务器，支持 AUTH、LIST、GET、PUT、CWD、PWD、QUIT。
- `client.c`：交互式命令行客户端，支持 auth/login、ls/get/put/cd/pwd/quit。

## 编译 (Linux)
```sh
gcc server.c -o server -lpthread -lcrypt
gcc client.c -o client
```

## 运行
1) 启动服务器（可选根目录，默认当前目录；认证成功后根目录会切换到该用户的 home）：
```sh
./server 2121 /path/to/root
```
2) 客户端连接并登录（可直接带上账户密码）：
```sh
./client 127.0.0.1 2121 <user> <pass>
```
   或先连接再在提示符输入 `auth <user> <pass>`。

## 客户端命令
- `auth <user> <pass>` / `login <user> <pass>`：登录 Linux 系统账户。
- `ls [path]`：列出目录，返回每行 `d|f size name`。
- `pwd`：显示当前远程路径（相对服务器根目录）。
- `cd <path>`：切换目录，`/` 表示根。
- `get <remote> [local]`：下载文件。
- `put <local> [remote]`：上传文件。
- `quit`：退出。

## 协议
- 连接后先发 `AUTH <user> <pass>`，通过后才可执行其他命令。
- 服务器回复 `OK` 或 `ERR <原因>`。
- `LIST`：`OK` 后多行条目，最后 `END`。
- `GET <path>`：`OK <size>` 后发送原始字节流，再发送 `END`。
- `PUT <path> <size>`：服务器回 `OK`，客户端发送字节流，服务器结束时发 `END`。
- 所有路径检查确保留在根目录内。

## 说明
- 认证依赖系统账户密码（/etc/shadow），需要以有权限的用户运行服务器（通常 root）。
- 仅支持 IPv4；错误处理简化，适合实验/演示使用。
