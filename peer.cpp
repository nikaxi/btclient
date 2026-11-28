#include "peer.h"
#include "utils.h"
#include <thread>
#include "client.h"

bool Peer::connect()
{
    // 创建 socket mac 上 SOCK_NONBLOCK 不支持，使用 fcntl 设置非阻塞
    socket_fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    if (socket_fd < 0)
    {
        std::cerr << "创建 socket 失败\n";
        return false;
    }

    // 设置 sockaddr_in 结构体
    struct sockaddr_in addr;
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port_());
    addr.sin_addr.s_addr = *(uint32_t *)ip.data();

    // 连接到 peer
    auto connection = client->get_connection();
    if (::connect(socket_fd, (struct sockaddr *)&addr, sizeof(addr)) == -1)
    {
        // EINPROGRESS 表示连接正在进行中，这是非阻塞模式下的正常情况
        if (errno != EINPROGRESS && errno != EWOULDBLOCK)
        {
            log_with_thread_id("connect socket_fd failed");
            ::close(socket_fd);
            return false;
        }
    }
    else
    {
        // 连接立即成功（如回环），直接发送握手
        handshake();
        handshake_state = 1;
    }
    // 统一注册可写事件，握手消息在 EPOLLOUT 回调中发送，再切为可读
    if (!connection->add(socket_fd, EPOLLOUT | EPOLLET, shared_from_this()))
    {
        ::close(socket_fd);
        return false;
    }
    return true;
}
bool Peer::read_exact(uint8_t *buffer, size_t len)
{
    size_t received = 0;
    while (received < len)
    {
        ssize_t n = ::recv(socket_fd, reinterpret_cast<char *>(buffer + received), len - received, 0);
        if (n <= 0)
        {
            if (n == -1 && (errno == EAGAIN || errno == EWOULDBLOCK))
            {
                continue;
            }
            else
            {
                log_with_thread_id("recv failed or connection closed");
            }
            return false; // 连接断开或出错
        }
        received += n;
    }
    return true;
}

void Peer::handshake()
{
    std::lock_guard<std::recursive_mutex> lock(mutex);
    // 构建 handshake 消息
    std::vector<uint8_t> handshake_msg(68);

    handshake_msg[0] = 19;                                                     // pstrlen
    auto info_hash = client->get_info_hash();                                  // 获取 info_hash
    const std::string pstr = "BitTorrent protocol";                            // pstr
    std::copy(pstr.begin(), pstr.end(), handshake_msg.begin() + 1);            // pstr
    std::fill(handshake_msg.begin() + 20, handshake_msg.begin() + 28, 0);      // reserved
    std::copy(info_hash.begin(), info_hash.end(), handshake_msg.begin() + 28); // info_hash
    const auto &my_peer_id = client->get_peer_id();
    std::copy(my_peer_id.begin(), my_peer_id.end(), handshake_msg.begin() + 48); // peer_id
    // 发送 handshake 消息
    if (!send_raw(handshake_msg.data(), handshake_msg.size()))
    {
        return;
    }
}

bool Peer::handle_piece_message(const std::vector<uint8_t> &payload)
{
    if (payload.size() < 9)
    {
        log_with_thread_id("payload 字节不足8");
        return false; // 至少需要 4(index) + 4(begin) + 1(data) 字节
    }

    uint32_t index = (payload[0] << 24) | (payload[1] << 16) | (payload[2] << 8) | payload[3];
    uint32_t begin = (payload[4] << 24) | (payload[5] << 16) | (payload[6] << 8) | payload[7];
    size_t block_len = payload.size() - 8;

    // 忽略非当前任务的分片（如被 choke/释放后对端仍发来的旧数据）
    if (current_task == -1 || index != (uint32_t)current_task)
    {
        LOG_WARN("[{}] Peer {} 收到非当前任务的分片 index={}, current_task={}", thread_id_str(std::this_thread::get_id()), to_string(), index, current_task);
        return false;
    }

    int expected_len = client->get_piece_len_at(index);
    if (begin % 16384 != 0 || begin + block_len > (uint32_t)expected_len)
    {
        LOG_WARN("[{}] Peer {} 分片{} 块越界: begin={}, len={}, expected={}", thread_id_str(std::this_thread::get_id()), to_string(), index, begin, block_len, expected_len);
        return false;
    }

    size_t block_index = begin / 16384;
    if (task_blocks.empty() || block_index >= task_blocks.size())
    {
        LOG_WARN("[{}] Peer {} 分片{} 块索引异常: {}", thread_id_str(std::this_thread::get_id()), to_string(), index, block_index);
        return false;
    }

    if (piece_buffer.size() < (size_t)expected_len)
    {
        piece_buffer.resize(expected_len, 0);
    }

    std::copy(payload.begin() + 8, payload.end(), piece_buffer.begin() + begin);
    if (!task_blocks[block_index])
    {
        task_blocks[block_index] = true;
        task_bytes_received += block_len;
    }

    // 全部块都收到才算整个分片完成
    if (task_bytes_received >= (size_t)expected_len)
    {
        client->set_piece_buffer(index, piece_buffer);
        piece_buffer.clear();
        task_blocks.clear();
        task_bytes_received = 0;
        LOG_INFO("分片{} 下载完成", index);
        return true;
    }
    return false;
}
bool Peer::send_interested()
{
    // 消息格式：4 字节长度 + 1 字节 ID (Interested 的 ID 是 2)
    std::cout << "[" << std::this_thread::get_id() << "][Peer] 发送感兴趣消息\n";

    uint8_t msg[5] = {0, 0, 0, 1, 2};
    if (!send_raw(msg, 5))
    {
        std::cout << "[" << std::this_thread::get_id() << "][Peer] 发送 Interested 消息失败\n";
        return false;
    }
    return true;
}
bool Peer::send_request(uint32_t index, uint32_t begin, uint32_t length)
{
    // Request 消息格式：4字节长度(13) + 1字节ID(6) + 4字节index + 4字节begin + 4字节length
    LOG_INFO("[{}] Peer {} 发送 Request 消息: index={}, begin={}, length={}", thread_id_str(std::this_thread::get_id()), to_string(), index, begin, length);
    uint8_t msg[17] = {0};

    // 1. 长度前缀 (13 = 1 + 4 + 4 + 4)
    msg[0] = 0;
    msg[1] = 0;
    msg[2] = 0;
    msg[3] = 13;
    // 2. 消息 ID (6 = Request)
    msg[4] = 6;

    // 3. 填充 Payload (大端序)
    msg[5] = (index >> 24) & 0xFF;
    msg[6] = (index >> 16) & 0xFF;
    msg[7] = (index >> 8) & 0xFF;
    msg[8] = index & 0xFF;

    msg[9] = (begin >> 24) & 0xFF;
    msg[10] = (begin >> 16) & 0xFF;
    msg[11] = (begin >> 8) & 0xFF;
    msg[12] = begin & 0xFF;

    msg[13] = (length >> 24) & 0xFF;
    msg[14] = (length >> 16) & 0xFF;
    msg[15] = (length >> 8) & 0xFF;
    msg[16] = length & 0xFF;

    return send_raw(msg, 17);

    return true;
}

bool Peer::process_incoming_message(const std::vector<uint8_t> &data)
{
    bool finished = false;
    auto thread_id = std::this_thread::get_id();
    // 验证消息长度和结构
    if (data.size() < 1)
    {
        LOG_WARN("[{}] 收到无效消息: 数据长度不足", thread_id_str(std::this_thread::get_id()));
        return false;
    }

    // 3. 读取 1 字节的消息 ID
    uint8_t msg_id = data[0];
    std::vector<uint8_t> payload = std::vector<uint8_t>(data.begin() + 1, data.end());

    // 4. 验证 payload 长度 (根据消息类型)
    switch (msg_id)
    {
    case 7: // Piece 消息需要至少 9 字节 (index:4, begin:4, block:1+)
        if (payload.size() < 9)
        {
            LOG_WARN("[{}] 收到无效 Piece 消息: 数据不足 {} bytes", thread_id_str(std::this_thread::get_id()), 9);
            return false;
        }
        break;
    }

    switch (msg_id)
    {
    case 0: // Choke
    {
        LOG_INFO("[{}] Peer {} 收到 Choke (被阻塞)", thread_id_str(std::this_thread::get_id()), to_string());
        // 放回当前任务，由其他 peer 继续下载
        if (current_task != -1)
        {
            client->release_task(current_task);
            current_task = -1;
            task_bytes_received = 0;
            task_blocks.clear();
        }
        break;
    }
    case 1: // Unchoke
    {
        LOG_INFO("[{}] Peer {} 收到 Unchoke (解除阻塞)", thread_id_str(std::this_thread::get_id()), to_string());
        if (current_task == -1)
        {
            int i = client->get_task();
            if (i == -1)
            {
                break; // 没有待下载任务
            }
            if (!peer_has_piece(i))
            {
                client->release_task(i);
                break; // 对方没有该分片，放回队列
            }
            assign_task(i);
        }
        request_blocks(current_task);
    }
    break;
    case 2:
        LOG_INFO("[{}] Peer {} 收到 Interested (对方感兴趣)", thread_id_str(std::this_thread::get_id()), to_string());
        break;
    // 握手消息
    case 3:
        LOG_INFO("[{}] Peer {} 收到 Not Interested (对方不感兴趣)", thread_id_str(std::this_thread::get_id()), to_string());
        break;
    case 4:
    {
        LOG_INFO("[{}] Peer {} 收到 Have 消息", thread_id_str(std::this_thread::get_id()), to_string());
        if (payload.size() >= 4)
        {
            uint32_t idx = (payload[0] << 24) | (payload[1] << 16) | (payload[2] << 8) | payload[3];
            size_t byte = idx / 8;
            if (bit_field.size() <= byte)
            {
                bit_field.resize(byte + 1, 0);
            }
            bit_field[byte] |= static_cast<uint8_t>(1 << (7 - (idx % 8)));
        }
        break;
    }
    case 5:
    {
        LOG_INFO("[{}] Peer {} 收到 Bitfield 消息", thread_id_str(std::this_thread::get_id()), to_string());
        bit_field = payload;
        send_interested(); // 发送感兴趣消息
        break;
    }
    case 7:
    { // Piece (实际数据)
        LOG_INFO("[{}] Peer {} 收到 Piece 消息", thread_id_str(std::this_thread::get_id()), to_string());
        finished = handle_piece_message(payload);
        // 是否已经下载完成
        if (finished)
        {
            current_task = -1;
            int i = client->get_task();
            if (i != -1)
            {
                if (!peer_has_piece(i))
                {
                    client->release_task(i);
                }
                else
                {
                    assign_task(i);
                    request_blocks(i);
                }
            }
        }
        break;
    }
    default:
        std::cout << "[" << thread_id << "][Peer] 收到未处理的消息 ID: " << (int)msg_id << std::endl;
        break;
    }
    return true;
}

void Peer::send_have(uint32_t index)
{
    // Have 消息格式：4字节长度(5) + 1字节ID(4) + 4字节index
    uint8_t msg[9] = {0};

    // 1. 长度前缀 (5 = 1 + 4)
    msg[0] = 0;
    msg[1] = 0;
    msg[2] = 0;
    msg[3] = 5;

    // 2. 消息 ID (4 = Have)
    msg[4] = 4;

    // 3. 填充 Payload (大端序)
    msg[5] = (index >> 24) & 0xFF;
    msg[6] = (index >> 16) & 0xFF;
    msg[7] = (index >> 8) & 0xFF;
    msg[8] = index & 0xFF;

    if (!send_raw(msg, 9))
    {
        std::cerr << "发送 Have 消息失败\n";
        return;
    }
    else
    {
        std::cout << "[" << std::this_thread::get_id() << "][Peer] 已发送 Have 消息: Index=" << index << std::endl;
    }
}

void Peer::read_data(int fd)
{
    // 同一连接只允许当前活跃 fd 处理；被 close 后的残余任务直接丢弃
    if (fd != socket_fd || socket_fd == -1)
    {
        return;
    }

    // 1. 把 socket 上可读数据全部读入缓冲区
    for (;;)
    {
        uint8_t buffer[16384];
        ssize_t bytes_received = ::recv(fd, buffer, sizeof(buffer), 0);
        if (bytes_received > 0)
        {
            recv_buffer.insert(recv_buffer.end(), buffer, buffer + bytes_received);
            continue;
        }
        if (bytes_received == 0)
        {
            LOG_INFO("[{}] Peer {} 对端关闭连接", thread_id_str(std::this_thread::get_id()), to_string());
            close_conn(fd);
            return;
        }
        if (errno == EINTR)
        {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK)
        {
            break; // 数据读完，进入解析
        }
        LOG_WARN("[{}] Peer {} recv 失败: {}", thread_id_str(std::this_thread::get_id()), to_string(), strerror(errno));
        close_conn(fd);
        return;
    }

    // 2. 握手还没完成：解析对端的 68 字节握手
    if (handshake_state == 1)
    {
        if (recv_buffer.size() < 68)
        {
            return; // 等待更多数据
        }
        std::vector<uint8_t> handshake_msg(recv_buffer.begin(), recv_buffer.begin() + 68);
        if (!valid_handshake(handshake_msg))
        {
            LOG_WARN("[{}] Peer {} 握手失败", thread_id_str(std::this_thread::get_id()), to_string());
            close_conn(fd);
            return;
        }
        handshake_state = 2; // 握手成功
        LOG_INFO("[{}] Peer {} 握手成功", thread_id_str(std::this_thread::get_id()), to_string());
        recv_buffer.erase(recv_buffer.begin(), recv_buffer.begin() + 68);
    }

    // 3. 循环解析缓冲区中所有完整的消息
    while (handshake_state == 2 && recv_buffer.size() >= 4)
    {
        uint32_t msg_len = (recv_buffer[0] << 24) | (recv_buffer[1] << 16) | (recv_buffer[2] << 8) | recv_buffer[3];
        if (msg_len == 0)
        {
            // Keep-Alive 消息，丢弃长度前缀，继续解析
            recv_buffer.erase(recv_buffer.begin(), recv_buffer.begin() + 4);
            continue;
        }
        if (msg_len > 16 * 1024 * 1024) // 消息过大，对端异常
        {
            LOG_WARN("[{}] Peer {} 消息过大: {} 字节", thread_id_str(std::this_thread::get_id()), to_string(), msg_len);
            close_conn(fd);
            return;
        }
        if (recv_buffer.size() < 4 + msg_len)
        {
            return; // 数据还没到齐，等下次 EPOLLIN
        }

        LOG_INFO("[{}] Peer {} 收到消息长度: {} 字节 recv_buffer: {}", thread_id_str(std::this_thread::get_id()), to_string(), msg_len, recv_buffer.size());
        std::vector<uint8_t> msg(recv_buffer.begin() + 4, recv_buffer.begin() + 4 + msg_len);
        process_incoming_message(msg);
        recv_buffer.erase(recv_buffer.begin(), recv_buffer.begin() + 4 + msg_len);
    }
}

void Peer::close_conn(int fd)
{
    std::lock_guard<std::recursive_mutex> lock(mutex);
    // 同一连接只能关闭一次
    if (fd != socket_fd || socket_fd == -1)
    {
        return;
    }

    // 把尚未完成的任务放回队列，供其他 peer 下载
    if (current_task != -1)
    {
        client->release_task(current_task);
        current_task = -1;
        task_bytes_received = 0;
        task_blocks.clear();
    }

    // 从 epoll 映射中移除，避免 fd 复用后的条目混乱
    auto conn = client->get_connection();
    if (conn)
    {
        conn->del_fd(fd);
    }

    ::close(fd);
    socket_fd = -1;
    LOG_INFO("[{}] Peer {} 关闭连接", thread_id_str(std::this_thread::get_id()), to_string());
}

void Peer::assign_task(int index)
{
    current_task = index;
    task_bytes_received = 0;
    piece_buffer.clear();
    task_blocks.clear();
    int expected_len = client->get_piece_len_at(index);
    size_t nblocks = (expected_len + 16383) / 16384;
    task_blocks.assign(nblocks, false);
}

void Peer::request_blocks(int index)
{
    int expected_len = client->get_piece_len_at(index);
    for (int offset = 0; offset < expected_len; offset += 16384)
    {
        uint32_t request_length = static_cast<uint32_t>(std::min(static_cast<size_t>(16384), static_cast<size_t>(expected_len - offset)));
        send_request(index, offset, request_length);
    }
}

bool Peer::peer_has_piece(uint32_t index) const
{
    if (bit_field.empty())
    {
        return true; // 对方未发 bitfield，乐观认为拥有
    }
    size_t byte = index / 8;
    if (byte >= bit_field.size())
    {
        return false;
    }
    return (bit_field[byte] & (1 << (7 - (index % 8)))) != 0;
}