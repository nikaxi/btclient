#ifndef CLIENT_H
#define CLIENT_H
#include "peer.h"
#include <vector>
#include <cstddef>
#include <array>
#include <cstdint>
#include <string>
#include <iostream>
#include <cstring>
#include <stdexcept>
#include <memory>
#include <mutex>
#include <atomic>
#include "torrent.h"
#include <thread>
#include <variant>
#include "log.h"
// 跨平台 Socket 头文件
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <sys/epoll.h>
#endif
#include <queue>
#include "peer_connection.h"

const int PORT = 6882;

class Client : public std::enable_shared_from_this<Client>
{
public:
    void set_bit(size_t bit_idx);
    bool is_bit_set(size_t bit_idx);
    bool is_piece_complete(size_t piece_idx);


    void add_peers(std::vector<std::shared_ptr<Peer>> &&peers_)
    {
        connection->add_peers(std::move(peers_));
    }

    bool get_peers(Torrent &torrent);

    void set_local_bit_field(const Torrent &torrent)
    {
        num_pieces = (int)torrent.info.pieces.size();      // 分片总数
        total_length = torrent.info.length;                // 种子总长度
        auto bitfield_size = (torrent.info.pieces.size() + 7) / 8; // 计算 bitfield 的字节数
        local_bit_field.resize(bitfield_size, 0);          // 初始化为全 0，
    }

    explicit Client(std::vector<std::uint8_t> &peer_id_, const std::vector<std::uint8_t> &info_hash_) 
    : peer_id(peer_id_), 
    info_hash(info_hash_),
    connection(std::make_shared<PeerConnection>(::epoll_create1(EPOLL_CLOEXEC))) // 创建 epoll 文件描述符
    {
        if (connection->get_epoll_fd() == -1)
        {
            throw std::runtime_error("Failed to create epoll file descriptor");
        } else {
            LOG_INFO("epoll_fd created: {}", connection->get_epoll_fd());
        }
    }

    ~Client()
    {
        // 先唤醒阻塞在 get_task 的工作线程，再通知事件循环退出并等待下载线程结束
        stop();
        connection->stop();
        if (download_thread.joinable())
        {
            download_thread.join();
        }
    }

    void stop()
    {
        stopped_ = true;
        task_cv.notify_all();
    }

    void set_piece_buffer(int index, const std::vector<std::uint8_t> &buffer);

    void download();

    bool download_finish();

    int get_progress()
    {
        std::lock_guard<std::mutex> lock(mtx); // 确保线程安全
        return progress;
    }

    void print_local_bitfield()
    {
        std::lock_guard<std::mutex> lock(mtx); // 确保线程安全
        std::cout << "Local Bitfield: ";
        for (const auto &byte : local_bit_field)
        {
            for (int i = 7; i >= 0; --i)
            {
                std::cout << ((byte >> i) & 1);
            }
            std::cout << " ";
        }
        std::cout << std::endl;
    }

    int get_task();

    std::vector<std::uint8_t> &get_info_hash()
    {
        return info_hash;
    }

    const std::vector<std::uint8_t> &get_peer_id() const
    {
        return peer_id;
    }

    int get_piece_len() const
    {
        return piece_length;
    }

    // 指定索引分片的实际长度（最后一个分片可能较短）
    int get_piece_len_at(int index) const;

    // 把下载中的任务放回队列（对端断开/阻塞时使用）
    void release_task(int index);

    void reset_task(int index)
    {
        std::lock_guard<std::mutex> lock(mtx); // 确保线程安全
        tasks.erase(index);                    // 移除任务状态，表示该 piece 可以重新下载
    }

    int get_epoll_fd() const
    {
        return connection->get_epoll_fd();
    }

    std::shared_ptr<PeerConnection> get_connection()
    {
        return connection;
    }

    void add_task(int task);

private:
    std::vector<std::uint8_t> peer_id;
    std::vector<std::uint8_t> local_bit_field;
    int progress = 0; // 下载进度，已下载的 piece 数量
    std::vector<std::uint8_t> info_hash;
    std::vector<std::uint8_t> piece_buffer; // 用于存储接收到的 piece 数据
    std::mutex mtx;                         // 用于保护 local_bit_field 和 piece_buffer 的互斥锁
    std::map<int, int> tasks;               // 用于存储每个 piece的下载状态，key 是 piece 索引，value 是下载状态（1: 下载中, 2: 已下载）
    int piece_length;                       // 每个 piece 的长度
    int num_pieces = 0;                     // 分片总数
    long long total_length = 0;             // 种子总长度
    std::shared_ptr<PeerConnection> connection; // 用于管理与 peer 的连接
    std::thread download_thread;                // 后台运行下载事件循环的线程
    std::atomic<bool> stopped_{false};
    std::queue<int> task_queue;
    std::condition_variable task_cv;
};

#endif