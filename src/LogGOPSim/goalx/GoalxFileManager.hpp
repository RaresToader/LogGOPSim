#pragma once

#include "TraceSchema.hpp"
#include "goalx/GoalxFormat.hpp"
#include "goalx/GoalxUtils.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <sys/mman.h>
#include <vector>

namespace goalx {

inline constexpr std::uint64_t LEGACY_MAGIC = 4223;         // the fixed 39-byte record format
inline constexpr std::uint64_t LEGACY_MAGIC_INVALID = 2342; // written by old --save-mem runs

/* One rank's block inside the mapping. */
struct RankBlock {
    std::uint32_t num_nodes = 0, num_roots = 0;
    const std::byte* roots = nullptr;    // num_roots entries of edge_bytes each
    const std::byte* records = nullptr;  // num_nodes records of record_bytes each
    const std::byte* appendix = nullptr; // the dependents lists
    std::uint64_t num_entries = 0;       // appendix entries inside the block
};

/*
 * Maps a trace read-only and parses its header and rank blocks. Reads GOALX
 * 1.1 and legacy (4223) files: a legacy file gets the schema that describes
 * its fixed records (Schema::legacy_layout), so everything after this treats
 * both formats alike. Errors end the program with the old Parser's messages.
 */
class GoalxFileManager {
  public:
    explicit GoalxFileManager(const std::filesystem::path& file);
    ~GoalxFileManager();

    GoalxFileManager(const GoalxFileManager&) = delete;
    GoalxFileManager& operator=(const GoalxFileManager&) = delete;

    const Schema& schema() const { return schema_; }
    bool legacy() const { return schema_.legacy; }
    const std::string& path() const { return path_; }
    const std::byte* mapping_start() const { return mapping_start_; }
    std::size_t mapping_length() const { return mapping_length_; }
    std::uint32_t num_ranks() const { return num_ranks_; }
    std::uint32_t max_cpu() const { return max_cpu_; }
    std::uint32_t max_nic() const { return max_nic_; }
    const std::vector<RankBlock>& ranks() const { return ranks_; }

    /* Ends the program with an error about this trace. */
    [[noreturn]] void fail(const std::string& msg) const {
        goalx::println(stderr, "Error: trace '{}': {}", path_, msg);
        std::exit(EXIT_FAILURE);
    }

  private:
    std::string path_;
    const std::byte* mapping_start_ = nullptr;
    std::size_t mapping_length_ = 0;
    Schema schema_;
    std::uint32_t num_ranks_ = 0;
    std::uint32_t max_cpu_ = 0;
    std::uint32_t max_nic_ = 0;
    std::vector<RankBlock> ranks_;

    void read_rank(std::uint32_t rank, const std::byte* start, const std::byte* end);
};

inline GoalxFileManager::GoalxFileManager(const std::filesystem::path& file)
    : path_{file.string()} {
    std::FILE* fd = std::fopen(path_.c_str(), "rb");
    if (fd == nullptr) {
        goalx::println(stderr, "Couldn't open input file {}!", path_);
        std::exit(EXIT_FAILURE);
    }
    mapping_length_ = get_file_size(fd);
    std::uint64_t magic = 0;
    if (std::fread(&magic, sizeof magic, 1, fd) != 1) magic = 0;
    if (magic == LEGACY_MAGIC_INVALID) {
        goalx::println(stderr,
                "This is serialized goal schedule was invalidated by a prior simulation run!");
        std::exit(EXIT_FAILURE);
    }
    if (magic != GOALX_MAGIC && magic != LEGACY_MAGIC) {
        goalx::println(stderr, "This is not a serialized goal schedule - the magic cookie is missing");
        std::exit(EXIT_FAILURE);
    }

    void* m = mmap(nullptr, mapping_length_, PROT_READ, MAP_PRIVATE, fileno(fd), 0);
    std::fclose(fd);
    if (m == MAP_FAILED) {
        std::perror("couldn't mmap the trace");
        std::exit(EXIT_FAILURE);
    }
    mapping_start_ = static_cast<const std::byte*>(m);
    const char* base = reinterpret_cast<const char*>(mapping_start_);

    if (magic == GOALX_MAGIC) {
        std::uint32_t header_len = 0;
        std::string err;
        if (!Schema::parse_header(base, mapping_length_, &schema_, &num_ranks_, &max_cpu_,
                                  &max_nic_, &header_len, &err)) {
            fail(err);
        }
        if (header_len + sizeof(std::uint64_t) * 2 * std::uint64_t{num_ranks_} >
            mapping_length_) {
            fail("jump table extends past the end of the file");
        }
        ranks_.reserve(num_ranks_);
        for (std::uint32_t r = 0; r < num_ranks_; r++) {
            std::uint64_t jump[2];
            std::memcpy(jump, base + header_len + sizeof(std::uint64_t) * 2 * r, sizeof jump);
            if (jump[0] > jump[1] || jump[1] > mapping_length_ ||
                jump[1] - jump[0] < sizeof(std::uint32_t) * 2 + GOALX_PADDING) {
                fail("jump table entry of rank " + std::to_string(r) + " is out of range");
            }
            // the padding after a rank's data holds no entries
            read_rank(r, mapping_start_ + jump[0], mapping_start_ + jump[1] - GOALX_PADDING);
        }
        return;
    }

    // legacy: magic, num_ranks (u32), max_cpu (u8), max_nic (u8), then the jump table, whose
    // offsets count from the byte after the magic cookie
    constexpr std::size_t fixed = sizeof(std::uint64_t) + sizeof(std::uint32_t) + 2;
    if (mapping_length_ < fixed) fail("file is too short for a legacy header");
    std::uint8_t c8 = 0, n8 = 0;
    std::memcpy(&num_ranks_, base + sizeof(std::uint64_t), sizeof num_ranks_);
    std::memcpy(&c8, base + sizeof(std::uint64_t) + sizeof(std::uint32_t), 1);
    std::memcpy(&n8, base + sizeof(std::uint64_t) + sizeof(std::uint32_t) + 1, 1);
    max_cpu_ = c8;
    max_nic_ = n8;
    if (fixed + sizeof(std::uint64_t) * 2 * std::uint64_t{num_ranks_} > mapping_length_) {
        fail("jump table extends past the end of the file");
    }
    schema_ = Schema::legacy_layout();
    const std::byte* after_magic = mapping_start_ + sizeof(std::uint64_t);
    const std::uint64_t avail = mapping_length_ - sizeof(std::uint64_t);
    ranks_.reserve(num_ranks_);
    for (std::uint32_t r = 0; r < num_ranks_; r++) {
        std::uint64_t jump[2];
        std::memcpy(jump, base + fixed + sizeof(std::uint64_t) * 2 * r, sizeof jump);
        if (jump[0] > jump[1] || jump[1] > avail) {
            fail("jump table entry of rank " + std::to_string(r) + " is out of range");
        }
        read_rank(r, after_magic + jump[0], after_magic + jump[1]);
    }
}

inline void GoalxFileManager::read_rank(std::uint32_t rank, const std::byte* start,
                                        const std::byte* end) {
    RankBlock b;
    if (end < start + 2 * sizeof(std::uint32_t)) {
        fail("rank " + std::to_string(rank) + " block is too short");
    }
    std::memcpy(&b.num_nodes, start, sizeof b.num_nodes);
    std::memcpy(&b.num_roots, start + sizeof(std::uint32_t), sizeof b.num_roots);
    b.roots = start + 2 * sizeof(std::uint32_t);
    b.records = b.roots + std::size_t{schema_.edge_bytes} * b.num_roots;
    b.appendix = b.records + std::size_t{schema_.record_bytes} * b.num_nodes;
    if (b.appendix > end) {
        fail("rank " + std::to_string(rank) + " claims " + std::to_string(b.num_nodes) +
             " nodes, but the trace ends before them");
    }
    b.num_entries = schema_.edge_bytes == 0
                        ? 0
                        : static_cast<std::uint64_t>(end - b.appendix) / schema_.edge_bytes;
    ranks_.push_back(b);
}

inline GoalxFileManager::~GoalxFileManager() {
    if (mapping_start_ != nullptr) munmap(const_cast<std::byte*>(mapping_start_), mapping_length_);
}

} // namespace goalx
