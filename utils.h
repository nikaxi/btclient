#ifndef UTILS_H
#define UTILS_H

#include <string>
#include <vector>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <fstream>
#include <sstream>
#include <algorithm>
#include <unordered_map>
#include <unordered_set>
#include <thread>
#include <mutex>
#include <format>
#include <openssl/sha.h>
#include <iomanip>
#include <map>
#include "bencode.hpp"
#include <sys/socket.h>
#include <variant>

#include <spdlog/spdlog.h>

using namespace bencode;

inline std::string thread_id_str(std::thread::id && id) {
    std::ostringstream oss;
    oss << id;
    return oss.str();
}
inline void log_with_thread_id(const char* msg = "") {
    spdlog::info("[{}] {}", thread_id_str(std::this_thread::get_id()), msg);
}

inline bool is_socket_sendable(int sockfd) {
    int error = 0;
    socklen_t len = sizeof(error);

    int ret = ::getsockopt(sockfd, SOL_SOCKET, SO_ERROR, &error, &len);
    if (ret < 0) return false ;

    if (error != 0) return false;
    return true;
}

inline std::string encode_binary(std::vector<std::uint8_t> &data) {
   std::string result;
   
   for (auto &byte : data) {
      result += std::format("{:02x}", byte);
   }
   return result;
}

inline std::vector<std::uint8_t> generate_info_hash(std::string &file_path) { 
    std::ifstream file(file_path, std::ios::binary);

    auto data = bencode::decode(file);
    auto dict = std::get<bencode::dict>(data); 
    // auto info_data = std::get<bencode::dict>(dict["info"]);
    // info_data is a bencode::data object, we need to encode it back to binary form
    // const std::string info_data_bytes = bencode::encode(dict["info"]);
    // info_data_bytes is a std::string, we can use its data() and size() to get the raw bytes for SHA1
    // std::array<uint8_t, 20> info_hash;
    // SHA1(reinterpret_cast<const unsigned char*>(info_data_bytes.data()), info_data_bytes.size(), info_hash.data());
    // 

    const std::string info_str = bencode::encode(dict["info"]);
    std::array<uint8_t, 20> info_hash;
    SHA1(reinterpret_cast<const unsigned char*>(info_str.data()), info_str.size(), info_hash.data());
    return std::vector<std::uint8_t>(info_hash.begin(), info_hash.end());
}
inline std::vector<std::uint8_t> generate_peer_id() {
    std::string peer_id = "-TR2940-";
    for (int i = 0; i < 12; i++) {
        peer_id += static_cast<char>(rand() % 256);
    }
    return std::vector<std::uint8_t>(peer_id.begin(), peer_id.end());
}




inline std::string parse_announce_url(const std::string &url) {
    std::string host; 
    size_t proto_pos = url.find("://");
    size_t path_pos = url.find('/', proto_pos + 3);

    if (path_pos != std::string::npos) {
        host = url.substr(0, path_pos);
    }
    return host;
}


inline std::string url_encode(const std::vector<std::uint8_t>& data) {
    std::ostringstream escaped;
    escaped.fill('0');
    escaped << std::hex;
    for (auto c : data) {
        escaped << '%' << std::setw(2) << static_cast<int>(c);
    }
    return escaped.str();
}

// 将 pieces 字节序列拆分为每个 piece 的哈希值，并存储在 map 中
inline std::map<std::uint32_t, std::vector<std::uint8_t>> split_pieces(const std::vector<std::uint8_t> &pieces) {
    std::map<std::uint32_t, std::vector<std::uint8_t>> pieces_map;
    size_t num_pieces = pieces.size() / 20; // 每个 piece 的哈希值为 20 字节
    for (size_t i = 0; i < num_pieces; ++i) {
        std::vector<std::uint8_t> piece_hash(pieces.begin() + i * 20, pieces.begin() + (i + 1) * 20);
        pieces_map[static_cast<std::uint32_t>(i)] = piece_hash;
    }
    return pieces_map;
}


inline void parse_announce(std::string& body) {
    auto d = bencode::decode(body);
    auto interval = std::get_if<bencode::integer>(&d["interval"].base());
    auto peers = std::get_if<bencode::string>(&d["peers"].base());
    // todo 待完善
}

#endif