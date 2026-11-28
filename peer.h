#ifndef PEER_H
#define PEER_H


#include <array>
#include <cstddef>
#include <cstdint>

#include <iostream>
#include <vector>
#include <cstddef>

#include <string>

#include <cstring>

#include <stdexcept>
#include <memory>
#include <mutex>
#include <atomic>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#endif

#include "utils.h"
#include "log.h"
#include <sys/epoll.h>

class Client;
struct Peer : public std::enable_shared_from_this<Peer>
{


    Peer(std::array<std::byte, 4> ip_, std::array<std::byte, 2> port_, Client *client_) : ip(ip_), port(port_), client(client_)

    {
    }
    Peer(Peer &&p)
    {
        ip = std::move(p.ip);
        port = std::move(p.port);
        client = p.client;
        piece_buffer = std::move(p.piece_buffer);
        socket_fd = p.socket_fd;
        recv_buffer = std::move(p.recv_buffer);
    }

    std::string to_string() const
    {
        char buffer[64];
        snprintf(buffer, sizeof(buffer), "%d.%d.%d.%d:%d",
                 std::to_integer<int>(ip[0]),
                 std::to_integer<int>(ip[1]),
                 std::to_integer<int>(ip[2]),
                 std::to_integer<int>(ip[3]),
                 (std::to_integer<int>(port[0]) << 8) | std::to_integer<int>(port[1]));
        return std::string(buffer);
    }

    // ip 的字符串形式
    std::string str_ip()
    {
        char buf[16]; // IPv4最长15字符 + '\0'1
        snprintf(buf, sizeof(buf), "%d.%d.%d.%d",
                 std::to_integer<int>(ip[0]),
                 std::to_integer<int>(ip[1]),
                 std::to_integer<int>(ip[2]),
                 std::to_integer<int>(ip[3]));
        return std::string(buf);
    }

    int port_()
    {
        return (std::to_integer<int>(port[0]) << 8) | std::to_integer<int>(port[1]);
    }

    bool connect();
    void handshake();
    bool send_interested();
    bool send_request(uint32_t index, uint32_t begin, uint32_t length);
    bool process_incoming_message(const std::vector<uint8_t> &payload);
    void send_have(uint32_t index);

    bool read_exact(uint8_t *buffer, size_t len);
    bool send_raw(const uint8_t *data, size_t len)
    {
        // 检查socket_fd
        if (!is_socket_sendable(socket_fd))
        {
            LOG_WARN("[{}] Peer {} socket_fd 不可用, 无法发送数据", thread_id_str(std::this_thread::get_id()), to_string());
            return false;
        }

        size_t sent = 0;
        while (sent < len)
        {
            ssize_t res = ::send(socket_fd, data + sent, len - sent, 0);
            // 发送失败或对端断开
            if (res <= 0)
            {
                if (res == -1 && (errno == EAGAIN || errno == EWOULDBLOCK))
                {
                    continue; // 非阻塞模式下，继续尝试发送
                }
                else
                {
                    log_with_thread_id("send failed or connection closed");
                    return false;
                }
            }
            sent += res;
        }
        return true;
    }

    void read_data(int fd);
    void close_conn(int fd);

    bool handle_piece_message(const std::vector<uint8_t> &payload);

    // 获取/继续请求当前任务的分片块
    void assign_task(int index);
    void request_blocks(int index);
    bool peer_has_piece(uint32_t index) const;

    void handle_events(int fd)
    {
        // 同一个 peer 可能被多个工作线程同时调度，必须串行化其状态访问
        std::lock_guard<std::recursive_mutex> lock(mutex);
        read_data(fd); // 读取数据
        return;
    }
    bool valid_handshake(std::vector<uint8_t> &handshake)
    {
        if (handshake.size() != 68)
        {
            return false;
        }
        if (handshake[0] != 19)
        {
            return false;
        }
        const std::string expected_pstr = "BitTorrent protocol";
        if (!std::equal(expected_pstr.begin(), expected_pstr.end(), handshake.begin() + 1))
        {
            return false;
        }
        return true;
    }

    int socket_fd = -1;
    std::vector<std::uint8_t> bit_field;
    std::vector<std::uint8_t> piece_buffer; // 用于存储接收到的 piece 数据
    Client *client;
    std::array<std::byte, 4> ip;
    std::array<std::byte, 2> port;
    std::atomic<int> handshake_state{0}; // 0: 未握手, 1: 握手中, 2: 已握手
    std::vector<uint8_t> recv_buffer; // 用于存储接收到的 piece 数据
    std::recursive_mutex mutex; // 可重入：read_data→close_conn 等链路会在同线程多次加锁
    int current_task = -1;      // 当前正在下载的 piece 索引，-1 表示空闲
    size_t task_bytes_received = 0;
    std::vector<bool> task_blocks;
};

#endif