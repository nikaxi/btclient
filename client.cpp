#include "client.h"
#include "peer.h"
#include <random>
#include "utils.h"
#include <fstream>
#include "torrent.h"
#include "bencode.hpp"
#include "utils.h"
#include <thread>
#include <mutex>
#include <condition_variable>

#define CPPHTTPLIB_OPENSSL_SUPPORT
#include "httplib.h"

using namespace bencode;

void Client::download()
{
    // 在后台线程运行事件循环，避免阻塞调用方（如 main 中的进度检查）
    if (download_thread.joinable())
    {
        return;
    }
    download_thread = std::thread([this] { connection->run(); });
}

bool Client::is_piece_complete(size_t piece_idx)
{ 
    // 起始位置
    auto bit_idx = piece_idx * 8; 
    for (auto i = bit_idx; i < bit_idx + 8; i++)
    {
        if (!is_bit_set(i))  {
            return false;
        }
    }
    return true;
}


void Client::set_bit(size_t idx)
{
    auto byte_idx = idx / 8;
    auto bit_idx = idx % 8;
    if (byte_idx >= local_bit_field.size())
    {
        local_bit_field.resize(byte_idx + 1, 0);
    }

    local_bit_field[byte_idx] |= static_cast<std::uint8_t>(1 << (7 - bit_idx));
}

bool Client::is_bit_set(size_t idx)
{
    auto byte_idx = idx / 8;
    auto bit_idx = idx % 8;
    if (byte_idx >= local_bit_field.size())
    {
        return false;
    }
    return static_cast<int>(local_bit_field[byte_idx] & static_cast<int>(1 << (7 - bit_idx))) != 0;
}

int Client::get_piece_len_at(int index) const
{
    if (piece_length <= 0 || num_pieces <= 0)
    {
        return piece_length;
    }
    if (index < num_pieces - 1)
    {
        return piece_length;
    }
    long long last = total_length - (long long)piece_length * (num_pieces - 1);
    if (last <= 0 || last > piece_length)
    {
        return piece_length;
    }
    return (int)last;
}

bool Client::get_peers(Torrent &torrent)
{
    // send request to announce_url
    // parse announce_url to get hos
    std::string host = parse_announce_url(torrent.announce);
    httplib::Client cli("http://tracker.opentrackr.org:1337");
    cli.set_connection_timeout(10); // 秒，避免 tracker 不可达时卡死
    cli.set_read_timeout(30);
    cli.set_follow_location(true); // follow redirects 解决302问题
    cli.set_address_family(AF_INET); // 只用IPv4 
    std::string url = "/announce?compact=1&info_hash=" + url_encode(std::vector(torrent.info_hash.begin(), torrent.info_hash.end())) + "&peer_id=" + url_encode(std::vector(peer_id.begin(), peer_id.end())) + "&port=" + std::to_string(PORT) + "&uploaded=0&event=started&downloaded=0&left=" + std::to_string(torrent.info.length);

    LOG_INFO("向 tracker {} 发送 announce 请求: {}" ,host,  url);

    httplib::Result res = cli.Get(url);
    if (res && res->status == 200)
    {
        auto d = bencode::decode(res->body);
        // interval 900 秒
        auto interval = std::get_if<bencode::integer>(&d["interval"]);
        auto peers_data = std::get_if<bencode::string>(&d["peers"]);
        if (!peers_data)
        {
            LOG_ERROR("tracker 返回异常，没有 compact peers 数据");
            return false;
        }

        const char* raw = peers_data->data();
        auto len = peers_data->size();
        std::vector<std::shared_ptr<Peer>> peers;
        for (auto i = 0; i+6 <= len; i += 6)
        {
            std::array<std::byte, 4> ip;
            std::array<std::byte, 2> port;
            for (auto j = 0; j < 4; j++)
            {
                ip[j] = static_cast<std::byte>(raw[i + j]);
            }
            for (auto j = 0; j < 2; j++)
            {
                port[j] = static_cast<std::byte>(raw[i + j + 4]);
            }
            peers.push_back(std::make_shared<Peer>(ip, port, this));
        }
        LOG_INFO("获取到 {} 个 peers", peers.size());
        if (peers.empty())
        {
            return false;
        }
        // 将 局部的peers 添加到 PeerConnection 中，并且只能是移动的方式
        connection->add_peers(std::move(peers)); // 将 peers 添加到 PeerConnection 中

        // 初始化任务队列
        for (int i=0; i< torrent.info.pieces.size(); ++i) {
            add_task(i);
        }
    }
    else
    {
        LOG_ERROR("announce 请求失败: {}", res ? ("status=" + std::to_string(res->status)) : httplib::to_string(res.error()));
        return false;
    }
    piece_length = torrent.info.piece_length; // 设置 piece_length
    num_pieces = (int)torrent.info.pieces.size();
    total_length = torrent.info.length;
    return true;
}

void Client::set_piece_buffer(int index, const std::vector<std::uint8_t> &buffer)
    {
        auto thread_id = thread_id_str(std::this_thread::get_id());
        std::lock_guard<std::mutex> lock(mtx);                     // 确保线程安全
        if (index < 0)
        {
            LOG_WARN("[{}] 非法的 piece 索引: {}", thread_id, index);
            return;
        }
        if (tasks.find(index) != tasks.end() && tasks[index] == 2) // 检查该 piece 是否正在下载
        {
            return;
        }
        if (tasks.find(index) != tasks.end() && tasks[index] == 1) // 检查该 piece 是否正在下载
        {
            tasks[index] = 2; // 标记该 piece 已下载
            progress++;       // 更新下载进度

            std::size_t pos = static_cast<std::size_t>(index) * static_cast<std::size_t>(piece_length);
            if (piece_buffer.size() < pos + buffer.size())
            {
                piece_buffer.resize(pos + buffer.size());
            }
            std::memcpy(piece_buffer.data() + pos, buffer.data(), buffer.size());
            set_bit(index);
            LOG_INFO("[{}] task: {} 下载完成", thread_id, index);
        }
    }

bool Client::download_finish()
{
    std::lock_guard<std::mutex> lock(mtx); // 与 set_piece_buffer/set_bit 串行化，避免遍历时 vector 被扩容
    int count = 0;
    // 检查所有 piece 是否都已下载
    for (size_t i = 0; i < local_bit_field.size() * 8; ++i)
    {
        if (is_bit_set(i))
        {
            count++;
        }
    }
    progress = count;
    if (num_pieces > 0 && count < num_pieces)
    {
        return false;
    }
    std::cout << "所有 Piece 已下载完成！" << std::endl;
    return true;
}

// 以piece下载为单位，不是piece内的16k block为单位下载
int Client::get_task()
{
    std::lock_guard<std::mutex> lock(mtx); // 确保线程安全（非阻塞，队列空则返回 -1，避免在持 peer 锁时阻塞工作线程）
    if (task_queue.empty()) {
        return -1;
    }
    int task = task_queue.front();
    task_queue.pop();
    tasks[task] = 1; // 标记该 piece 正在下载
    return task;
}

void Client::add_task(int task) {
    std::lock_guard<std::mutex> lock(mtx); // 确保线程安全
    task_queue.push(task);
    task_cv.notify_one();
}

void Client::release_task(int index)
{
    std::lock_guard<std::mutex> lock(mtx); // 确保线程安全
    if (index < 0)
    {
        return;
    }
    auto it = tasks.find(index);
    if (it == tasks.end() || it->second == 2)
    {
        return; // 未分配或已完成，不需要放回
    }
    tasks.erase(index);          // 回到未分配状态
    task_queue.push(index);      // 重新入队，供其他 peer 下载
    task_cv.notify_one();
}