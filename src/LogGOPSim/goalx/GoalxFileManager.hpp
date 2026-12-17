#pragma once

#include "TraceSchema.hpp"
#include "goalx/GoalxRequirements.hpp"
#include "goalx/GoalxUtils.hpp"

#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <print>
#include <sys/mman.h>
#include <type_traits>
#include <unistd.h>

namespace goalx {

/* Legacy traces: this magic cookie, then the fixed 39-byte records of Schema::legacy_layout(). */
inline constexpr std::uint64_t LEGACY_MAGIC = 4223;

class GoalxFileManager {
  public:
    GoalxFileManager(const std::filesystem::path& file);

    ~GoalxFileManager();

    // it owns the mapping
    GoalxFileManager(const GoalxFileManager&) = delete;
    GoalxFileManager& operator=(const GoalxFileManager&) = delete;

    const Schema& schema() const { return schema_; }
    const std::byte* mapping_start() const { return mapping_start_; }
    std::uint32_t max_cpu() const { return max_cpu_; }
    std::uint32_t max_nic() const { return max_nic_; }
    std::uint32_t num_ranks() const { return num_ranks_; }
    const std::byte* jump_table_start() const { return jump_table_start_; }
    /* What the jump table's offsets count from (legacy: the byte after the magic cookie). */
    const std::byte* ranks_start() const { return ranks_start_; }

  private:
    const std::byte* mapping_start_;
    const std::byte* jump_table_start_;
    const std::byte* ranks_start_;
    std::size_t mapping_length_;  // The file's size.
    std::size_t reserved_length_; // The mapping's: the file and at least kReadSlack zero bytes.
    Schema schema_;
    std::uint32_t num_ranks_;
    std::uint32_t max_cpu_;
    std::uint32_t max_nic_;

    void read_legacy_header(std::size_t pos);
};

/*
 * The decoders read every field with one 8-byte load at the field's byte offset, clamped to the
 * last 8 bytes of the record. A record can be shorter than 8 bytes (a small packed trace), so a
 * load of the file's last record may reach up to 7 bytes past the end of the file: the mapping
 * is followed by at least this many readable zero bytes.
 */
inline constexpr std::size_t kReadSlack = 8;

GoalxFileManager::GoalxFileManager(const std::filesystem::path& file) {
    using clock = std::chrono::steady_clock;
    clock::time_point start_parse_header = clock::now();

    std::FILE* fd = std::fopen(file.c_str(), "rb");
    if (fd == NULL) {
        std::println(stderr, "Couldn't open input file {}!", file.c_str());
        std::exit(EXIT_FAILURE);
    }
    mapping_length_ = get_file_size(fd);
    if (mapping_length_ < GOALX_OFF_FIELDS) {
        std::println(stderr, "File is too short for a GOALX header!");
        std::exit(EXIT_FAILURE);
    }

    // reserve zero pages for the file and the slack, then map the file over their start
    const std::size_t page = static_cast<std::size_t>(sysconf(_SC_PAGESIZE));
    reserved_length_ = (mapping_length_ + kReadSlack + page - 1) / page * page;
    void* area = mmap(NULL, reserved_length_, PROT_READ, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (area == MAP_FAILED ||
        mmap(area, mapping_length_, PROT_READ, MAP_PRIVATE | MAP_FIXED, fileno(fd), 0) == MAP_FAILED) {
        std::println(stderr, "Couldn't mmap the trace!");
        std::exit(EXIT_FAILURE);
    }
    mapping_start_ = static_cast<const std::byte*>(area);
    std::fclose(fd);

    std::size_t pos = 0;
    std::uint64_t magic_cookie, hash;
    std::uint32_t header_len;
    std::uint16_t version, num_fields, num_meta;
    std::uint8_t endianness;

    get(mapping_start_, pos, magic_cookie);
    ranks_start_ = mapping_start_;
    if (magic_cookie == LEGACY_MAGIC) {
        read_legacy_header(pos);
        return;
    }
    if (magic_cookie != GOALX_MAGIC) {
        std::println(stderr, "Expected GOALX magic cookie {} corresponding, but got {}!",
                     GOALX_MAGIC, magic_cookie);
        std::exit(EXIT_FAILURE);
    }

    get(mapping_start_, pos, version);
    if (version != GOALX_VERSION) {
        std::println(stderr, "Expected GOALX version {}, but got {}!", GOALX_VERSION, version);
        std::exit(EXIT_FAILURE);
    }

    get(mapping_start_, pos, endianness);
    if (endianness != GOALX_ENDIAN_LITTLE || !is_host_little_endian()) {
        std::println(stderr, "Expected little endianness!");
        std::exit(EXIT_FAILURE);
    }

    get(mapping_start_, pos, schema_.flags);

    get(mapping_start_, pos, header_len);
    if (header_len < GOALX_OFF_FIELDS || header_len > mapping_length_) {
        std::println(stderr, "Header length field out of bounds!");
        std::exit(EXIT_FAILURE);
    }

    get(mapping_start_, pos, hash);
    get(mapping_start_, pos, num_ranks_);
    get(mapping_start_, pos, max_cpu_);
    get(mapping_start_, pos, max_nic_);
    get(mapping_start_, pos, num_fields);
    get(mapping_start_, pos, schema_.record_bits);
    get(mapping_start_, pos, schema_.record_bytes);
    get(mapping_start_, pos, num_meta);

    get(mapping_start_, pos, schema_.edge_bytes);
    if (!(schema_.edge_bytes >= 1 && schema_.edge_bytes <= 4)) {
        std::println(stderr, "The edge bytes must be between 1 and 4!");
        std::exit(EXIT_FAILURE);
    }
    pos += 7;

    if (pos != GOALX_OFF_FIELDS) {
        std::println(stderr, "Mismatch between file manager and header size!");
        std::exit(EXIT_FAILURE);
    }

    for (std::uint16_t i = 0; i < num_fields; i++) {
        FieldDesc f;
        std::uint8_t name_len, reserved;
        if (pos + GOALX_RECORD_LEN > header_len) {
            std::println(stderr, "Truncated record!");
            std::exit(EXIT_FAILURE);
        }
        get(mapping_start_, pos, f.kind);
        get(mapping_start_, pos, f.bit_offset);
        get(mapping_start_, pos, f.width);
        get(mapping_start_, pos, f.flags);
        get(mapping_start_, pos, f.op_mask);
        get(mapping_start_, pos, reserved);
        get(mapping_start_, pos, f.dflt);
        get(mapping_start_, pos, f.max_value);
        get(mapping_start_, pos, name_len);
        if (pos + name_len > header_len) {
            std::println(stderr, "Truncated field name!");
            std::exit(EXIT_FAILURE);
        }
        f.name = std::string(reinterpret_cast<const char*>(mapping_start_ + pos), name_len);
        pos += name_len;
        // what the decoders' single 8-byte load relies on (the schema hash does not check it)
        if (f.width > 64 || (f.bit_offset % 8) + f.width > 64 ||
            std::uint32_t{f.bit_offset} + f.width > schema_.record_bits) {
            std::println(stderr, "Field {} (bits {}, width {}) is not a valid field of a {}-bit "
                                 "record!", f.name, f.bit_offset, f.width, schema_.record_bits);
            std::exit(EXIT_FAILURE);
        }
        if (schema_.find(f.name) != nullptr) {
            std::println(stderr, "Field name {} declared twice!", f.name);
            std::exit(EXIT_FAILURE);
        }
        schema_.fields.push_back(f);
    }

    for (std::uint16_t i = 0; i < num_meta; i++) {
        std::uint16_t key_len, value_len;
        if (pos + sizeof(key_len) > header_len) {
            std::println(stderr, "Truncated metadata!");
            std::exit(EXIT_FAILURE);
        }
        get(mapping_start_, pos, key_len);
        if (pos + key_len + sizeof(value_len) > header_len) {
            std::println(stderr, "Truncated metadata!");
            std::exit(EXIT_FAILURE);
        }
        std::string key(reinterpret_cast<const char*>(mapping_start_ + pos), key_len);
        pos += key_len;
        get(mapping_start_, pos, value_len);
        if (pos + value_len > header_len) {
            std::println(stderr, "Truncated metadata!");
            std::exit(EXIT_FAILURE);
        }
        schema_.meta.push_back(std::make_pair(
            key, std::string(reinterpret_cast<const char*>(mapping_start_ + pos), value_len)));
        pos += value_len;
    }

    if (schema_.record_bytes != (schema_.record_bits + 7) / 8) {
        std::println(stderr, "Record size does not match record bits!");
        std::exit(EXIT_FAILURE);
    }
    if (schema_.hash() != hash) {
        std::println(stderr, "Schema hash mismatch, the header is corrupt!");
        std::exit(EXIT_FAILURE);
    }
    if (header_len + sizeof(uint64_t) * 2 * num_ranks_ > mapping_length_) {
        std::println(stderr, "Jump table extends past the end of the file!");
        std::exit(EXIT_FAILURE);
    }
    jump_table_start_ = mapping_start_ + header_len;

    clock::time_point end_parse_header = clock::now();
    auto parse_time_sec =
        std::chrono::duration<double>(end_parse_header - start_parse_header).count();
    std::println("Header parse time {:.5f} seconds", parse_time_sec);
}

/* num_ranks (u32), max_cpu (u8), max_nic (u8), then the jump table. */
void GoalxFileManager::read_legacy_header(std::size_t pos) {
    std::uint8_t max_cpu, max_nic;
    get(mapping_start_, pos, num_ranks_);
    get(mapping_start_, pos, max_cpu);
    get(mapping_start_, pos, max_nic);
    max_cpu_ = max_cpu;
    max_nic_ = max_nic;
    if (pos + sizeof(uint64_t) * 2 * num_ranks_ > mapping_length_) {
        std::println(stderr, "Jump table extends past the end of the file!");
        std::exit(EXIT_FAILURE);
    }
    schema_ = Schema::legacy_layout();
    jump_table_start_ = mapping_start_ + pos;
    ranks_start_ = mapping_start_ + sizeof(std::uint64_t);
}

GoalxFileManager::~GoalxFileManager() {
    if (munmap(const_cast<std::byte*>(mapping_start_), reserved_length_)) {
        std::println("Cannot unmmap the file!");
        std::exit(EXIT_FAILURE);
    }
}

} // namespace goalx