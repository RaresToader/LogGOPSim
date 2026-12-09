/*
 * LogGOPSim on the goalx/ reader: reads GOALX 1.1 and legacy traces through
 * any decoder (the C decoder table or the template GenericDecoder) and keeps
 * the command line and output of the classic simulator (LogGOPSim.cpp).
 */
#include "Network.hpp"
#include "Noise.hpp"
#include "TimelineVisualization.hpp"
#include "goalx/GoalxFileManager.hpp"
#include "goalx/GoalxFormat.hpp"
#include "goalx/GoalxParser.hpp"
#include "goalx/GoalxProfile.hpp"
#include "goalx/SimulatorNodeProperties.hpp"
#include "goalx/decoders/GoalxGenericDecoder.hpp"
#include "goalx/decoders/GoalxTableDecoder.hpp"
#include "loggopsim_cmdline.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <list>
#include <queue>
#include <string>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unordered_map>
#include <utility>
#include <vector>

// build_info.h is written by the Makefile; a CMake build passes the same macros on the command line
#if !defined(GOALX_BUILD_COMMIT) && defined(__has_include)
#if __has_include("build_info.h")
#include "build_info.h"
#endif
#endif
#ifndef GOALX_BUILD_COMMIT
#define GOALX_BUILD_COMMIT "unknown"
#endif
#ifndef GOALX_BUILD_FLAGS
#define GOALX_BUILD_FLAGS "unknown"
#endif

#if defined(__GNUC__)
#define MATCH_INLINE inline __attribute__((always_inline))
#else
#define MATCH_INLINE inline
#endif

namespace {

using Node = SimulatorNode;
using Clock = std::chrono::steady_clock;

double since(Clock::time_point t) { return std::chrono::duration<double>(Clock::now() - t).count(); }

struct ruqelem_t {
    btime_t starttime; // only for visualization
    uint32_t size, src, tag, offset;
};

#ifdef LIST_MATCH
using ruq_t = std::list<ruqelem_t>;

/* the number of elements searched, -1 if nothing matched */
MATCH_INLINE int match(const Node& elem, ruq_t& q, ruqelem_t& retelem, bool print) {
    int match_attempts = 0;

    if (print)
        goalx::println("++ [{}] searching matching queue for src {} tag {}", elem.rank, elem.peer,
                elem.tag);
    for (auto iter = q.begin(); iter != q.end(); ++iter) {
        match_attempts++;
        if (elem.peer == ANY_SOURCE || iter->src == ANY_SOURCE || iter->src == elem.peer) {
            if (elem.tag == ANY_TAG || iter->tag == ANY_TAG || iter->tag == elem.tag) {
                retelem = *iter;
                q.erase(iter);
                return match_attempts;
            }
        }
    }
    return -1;
}
#else
struct TagSrcHash {
    std::size_t operator()(const std::pair<uint32_t, uint32_t>& x) const {
        return (x.first >> 16) + x.second;
    }
};
// keyed by (tag, src); no wildcards, as in the classic simulator
using ruq_t = std::unordered_map<std::pair<uint32_t, uint32_t>, std::queue<ruqelem_t>, TagSrcHash>;

MATCH_INLINE int match(const Node& elem, ruq_t& q, ruqelem_t& retelem, bool print) {
    if (print)
        goalx::println("++ [{}] searching matching queue for src {} tag {}", elem.rank, elem.peer,
                elem.tag);
    auto iter = q.find(std::make_pair(elem.tag, elem.peer));
    if (iter == q.end() || iter->second.empty()) return -1;
    retelem = iter->second.front();
    iter->second.pop();
    return 0;
}
#endif

void enqueue(ruq_t& q, const ruqelem_t& e) {
#ifdef LIST_MATCH
    q.push_back(e);
#else
    q[std::make_pair(e.tag, e.src)].push(e);
#endif
}

/* ---- profiling wrappers (GoalxProfile.hpp): plain calls unless built with -DGOALX_PROFILE ---- */
namespace prof = goalx::prof;

/* match() on the unexpected (uq) or posted (rq) queue of rank */
MATCH_INLINE int match_p(const Node& elem, ruq_t& q, ruqelem_t& ret, bool print, bool unexpected, uint32_t rank) {
    prof::Scope s(prof::MATCH);
    const int r = match(elem, q, ret, print);
    prof::count(prof::MATCH_CALLS);
#ifdef LIST_MATCH
    prof::count(prof::MATCH_ATTEMPTS, r >= 0 ? r : prof::queue_len(unexpected, rank));
#else
    prof::count(prof::MATCH_ATTEMPTS);
#endif
    if (r >= 0) prof::queue_len(unexpected, rank, -1);
    return r;
}

inline void enqueue_p(ruq_t& q, const ruqelem_t& e, bool unexpected, uint32_t rank) {
    prof::Scope s(prof::MATCH);
    enqueue(q, e);
    prof::queue_len(unexpected, rank, +1);
}

template <class Q> inline typename Q::value_type pop_p(Q& q) {
    prof::Scope s(prof::QUEUE);
    typename Q::value_type e = q.top();
    q.pop();
    prof::count(prof::QUEUE_POP);
    return e;
}

template <class Q, class T> inline void push_p(Q& q, const T& e) {
    prof::Scope s(prof::QUEUE);
    q.push(e);
    prof::count(prof::QUEUE_PUSH);
    prof::max(prof::MAX_AQ, q.size());
}

/* parser calls: decoding plus dependency bookkeeping */
template <class P> inline void started_p(P& parser, uint32_t rank, uint32_t offset) {
    prof::Scope s(prof::PARSER);
    parser.MarkNodeAsStarted(rank, offset);
    prof::count(prof::PARSER_CALLS);
}
template <class P> inline void done_p(P& parser, uint32_t rank, uint32_t offset) {
    prof::Scope s(prof::PARSER);
    parser.MarkNodeAsDone(rank, offset);
    prof::count(prof::PARSER_CALLS);
}
template <class P, class V> inline void executable_p(P& parser, V& free_ops, uint32_t rank) {
    prof::Scope s(prof::PARSER);
    const std::size_t before = free_ops.size();
    parser.GetExecutableNodes(free_ops, rank);
    prof::count(prof::PARSER_CALLS);
    prof::count(prof::NODES_DECODED, free_ops.size() - before);
}

/* seconds spent in each load phase (TIMING line, --emit-results) */
struct LoadTiming {
    Clock::time_point start;
    double header_s = 0, validate_s = 0, decoder_init_s = 0, counters_s = 0;
};

/* what the simulation needs to know about the trace besides the graph */
struct TraceInfo {
    const goalx::GoalxFileManager& fm;
    uint32_t max_cpu, max_nic; // after --cpu-from / --nic-from
    const char* build;
};

/* JSON string literal */
std::string json_str(const std::string& v) {
    std::string out = "\"";
    for (char c : v) {
        if (c == '"' || c == '\\') {
            out += '\\';
            out += c;
        } else if (static_cast<unsigned char>(c) < 0x20) {
            char buf[8];
            std::snprintf(buf, sizeof buf, "\\u%04x", c);
            out += buf;
        } else {
            out += c;
        }
    }
    return out + "\"";
}

/* one JSON object with this run's measurements and the build that produced them (for audit and
 * plots) */
void emit_results(const char* path, const TraceInfo& t, const char* decoder,
                  const LoadTiming& timing, double sim_s, std::uint64_t events,
                  std::uint64_t max_finish) {
    struct stat st;
    const long long bytes = stat(t.fm.path().c_str(), &st) == 0 ? st.st_size : -1;
    struct rusage ru;
    getrusage(RUSAGE_SELF, &ru);
#ifdef __APPLE__
    const unsigned long long rss = ru.ru_maxrss; // bytes
#else
    const unsigned long long rss = ru.ru_maxrss * 1024ULL; // KiB
#endif
    const Schema& s = t.fm.schema();
    FILE* f = std::fopen(path, "w");
    if (f == nullptr) {
        std::perror(path);
        std::exit(EXIT_FAILURE);
    }
    goalx::println(f, "{{");
    goalx::println(f, "  \"trace\": {},", json_str(t.fm.path()));
    goalx::println(f, "  \"trace_bytes\": {},", bytes);
    goalx::println(f, "  \"format\": {},", json_str(s.legacy ? "legacy" : "goalx-1.1"));
    goalx::println(f, "  \"schema_hash\": {},", json_str(s.legacy ? "legacy" : goalx::format("{:016x}", s.hash())));
    goalx::println(f, "  \"decoder\": {},", json_str(decoder));
    goalx::println(f, "  \"build\": {},", json_str(t.build));
    goalx::println(f, "  \"compiler\": {},", json_str(__VERSION__));
    goalx::println(f, "  \"cxxflags\": {},", json_str(GOALX_BUILD_FLAGS));
    goalx::println(f, "  \"git_commit\": {},", json_str(GOALX_BUILD_COMMIT));
    goalx::println(f, "  \"header_s\": {:.9f},", timing.header_s);
    goalx::println(f, "  \"validate_s\": {:.9f},", timing.validate_s);
    goalx::println(f, "  \"decoder_init_s\": {:.9f},", timing.decoder_init_s);
    goalx::println(f, "  \"counters_s\": {:.9f},", timing.counters_s);
    goalx::println(f, "  \"sim_s\": {:.9f},", sim_s);
    goalx::println(f, "  \"events\": {},", events);
    goalx::println(f, "  \"peak_rss_bytes\": {},", rss);
    goalx::println(f, "  \"max_finish_time\": {}", max_finish);
    goalx::println(f, "}}");
    std::fclose(f);
}

/* ---- decode-only benchmark: replays decoder calls, no simulation ---- */

/* every node of every rank in file order, four calls each */
std::vector<GoalxCall> sequential_calls(const goalx::GoalxFileManager& fm) {
    std::vector<GoalxCall> calls;
    for (uint32_t r = 0; r < fm.num_ranks(); r++) {
        for (uint32_t i = 0; i < fm.ranks()[r].num_nodes; i++) {
            for (uint32_t k = 0; k < 4; k++) calls.push_back(goalx_call(r, i, k));
        }
    }
    return calls;
}

/* false (with a message) if a recorded call does not fit this trace */
bool check_calls(const std::vector<GoalxCall>& calls, const goalx::GoalxFileManager& fm,
                 std::string* err) {
    for (std::size_t i = 0; i < calls.size(); i++) {
        const uint32_t r = calls[i].rank, idx = calls[i].idx_and_kind & 0x3FFFFFFFu;
        if (r >= fm.num_ranks() || idx >= fm.ranks()[r].num_nodes) {
            *err = "recorded call " + std::to_string(i) + " (rank " + std::to_string(r) +
                   ", node " + std::to_string(idx) + ") does not fit this trace";
            return false;
        }
    }
    return true;
}

/* calls the decoder as the simulator does; returns a checksum of everything decoded */
template <goalx::Decoder D>
uint64_t replay(const std::vector<GoalxCall>& calls, const D& dec,
                const goalx::GoalxFileManager& fm) {
    uint64_t sum = 0;
    const std::size_t rb = fm.schema().record_bytes;
    typename D::node_type op{};
    for (const GoalxCall& c : calls) {
        const uint32_t r = c.rank;
        const uint32_t idx = c.idx_and_kind & 0x3FFFFFFFu;
        const std::byte* rec = fm.ranks()[r].records + rb * idx;
        switch (c.idx_and_kind >> 30) {
        case GOALX_CALL_DECODE_OP:
            dec.read_node(rec, r, idx, op);
            sum += op.type + op.peer + op.size + op.tag + op.cpu + op.nic;
            break;
        case GOALX_CALL_DEPCNT:
            sum += dec.depcnt(rec, r, idx);
            break;
        case GOALX_CALL_DONE_EDGES: {
            const goalx::EdgeRange e = dec.done_edges(rec, r, idx);
            sum += e.count + e.first;
        } break;
        default: {
            const goalx::EdgeRange e = dec.start_edges(rec, r, idx);
            sum += e.count + e.first;
        } break;
        }
    }
    return sum;
}

template <goalx::Decoder D>
int bench_decode(const gengetopt_args_info& args, const TraceInfo& t, const D& dec,
                 const char* suffix) {
    std::vector<GoalxCall> calls;
    std::string order = args.bench_order_arg;
    if (order == "file") {
        calls = sequential_calls(t.fm);
    } else {
        FILE* f = std::fopen(order.c_str(), "rb");
        if (f == nullptr) {
            std::perror(order.c_str());
            return EXIT_FAILURE;
        }
        GoalxCall c;
        while (std::fread(&c, sizeof c, 1, f) == 1) calls.push_back(c);
        std::fclose(f);
        std::string err;
        if (!check_calls(calls, t.fm, &err)) {
            goalx::println(stderr, "Error: {}", err);
            return EXIT_FAILURE;
        }
        order = "sim";
    }
    int reps = args.bench_decode_arg < 1 ? 1 : args.bench_decode_arg;
    uint64_t checksum = 0;
    double s = 0;
    while (true) {
        const auto t0 = Clock::now();
        for (int rep = 0; rep < reps; rep++) checksum = replay(calls, dec, t.fm);
        s = since(t0);
        if (s >= args.bench_min_seconds_arg || reps >= (1 << 28)) break;
        reps *= 2;
    }
    // records / records_per_s: as before the call replay (four calls per record), for existing
    // scripts
    uint64_t records = 0;
    for (const goalx::RankBlock& b : t.fm.ranks()) records += b.num_nodes;
    const double calls_per_s = s > 0 ? calls.size() * static_cast<double>(reps) / s : 0.0;
    goalx::println("DECODE: decoder={}{} build={} order={} records={} calls={} reps={} seconds={:.6f} "
            "records_per_s={:.1f} calls_per_s={:.1f} checksum={}",
            dec.name(), suffix, t.build, order, records, calls.size(), reps, s, calls_per_s / 4,
            calls_per_s, checksum);
    return 0;
}

/* ---- the simulation ---- */

template <goalx::Decoder D>
int simulate(gengetopt_args_info& args_info, const TraceInfo& t, const D& decoder,
             LoadTiming timing) {

#ifdef STRICT_ORDER
    btime_t aqtime = 0;
#endif

#ifndef LIST_MATCH
    if (args_info.qstat_given) {
        goalx::println("WARNING: --qstat option provided, but LogGOPSim was compiled with LIST_MATCH;\n"
                "         statistics on match queue behavior are NOT valid.\n");
    }
#endif

    const auto t_counters = Clock::now();
    goalx::Parser<D> parser{t.fm, decoder};
    timing.counters_s = since(t_counters);
    const double load_s = since(timing.start);
    prof::snapshot_memory(false);

    const int o = args_info.LogGOPS_o_arg;
    const int O = args_info.LogGOPS_O_arg;
    const int g = args_info.LogGOPS_g_arg;
    const int L = args_info.LogGOPS_L_arg;
    const int G = args_info.LogGOPS_G_arg;
    const bool print = args_info.verbose_given;
    const uint32_t S = args_info.LogGOPS_S_arg;

    const uint32_t num_ranks = t.fm.num_ranks();
    prof::init(num_ranks);
    const uint32_t ncpus = t.max_cpu + 1;
    const uint32_t nnics = t.max_nic + 1;

    Network net(&args_info);

    goalx::println("size: {} ({} CPUs, {} NICs); L={}, o={} g={}, G={}, O={}, P={}, S={}", num_ranks,
            ncpus, nnics, L, o, g, G, O, num_ranks, S);

    TimelineVisualization tlviz(&args_info, num_ranks);
    Noise osnoise(&args_info, num_ranks);

    // match queue statistics (--qstat)
    std::vector<int> rq_max, uq_max;
    std::vector<std::vector<std::pair<int, btime_t>>> rq_matches, uq_matches, rq_misses, uq_misses;
    std::vector<std::vector<btime_t>> rq_times, uq_times;
    if (args_info.qstat_given) {
        rq_max.assign(num_ranks, 0);
        uq_max.assign(num_ranks, 0);
        rq_matches.resize(num_ranks);
        uq_matches.resize(num_ranks);
        rq_misses.resize(num_ranks);
        uq_misses.resize(num_ranks);
        rq_times.resize(num_ranks);
        uq_times.resize(num_ranks);
    }

    std::priority_queue<Node, std::vector<Node>, aqcompare_func> active_queue;
    std::vector<ruq_t> rq(num_ranks), uq(num_ranks); // receive queue, unexpected queue

    // next available time for o, g(receive) and g(send)
    std::vector<std::vector<btime_t>> nexto(num_ranks), nextgr(num_ranks), nextgs(num_ranks);
    for (uint32_t i = 0; i < num_ranks; i++) {
        nexto[i].assign(ncpus, 0);
        nextgr[i].assign(nnics, 0);
        nextgs[i].assign(nnics, 0);
    }
#ifdef HOSTSYNC
    std::vector<btime_t> hostsync(num_ranks);
#endif

    const auto tsim = Clock::now();
    prof::loop_begin();

    // every node is an event; every message adds one (--progress)
    uint64_t num_events = parser.num_nodes();
    std::vector<Node> free_ops;
    for (uint32_t rank = 0; rank < num_ranks; rank++) {
        executable_p(parser, free_ops, rank);
        std::sort(free_ops.begin(), free_ops.end(), gnp_op_comp_func());
        for (Node& node : free_ops) {
            node.time = 0;
#ifdef STRICT_ORDER
            node.ts = aqtime++;
#endif
            switch (node.type) {
            case OP_LOCOP:
                if (print) goalx::println("init {} ({},{}) loclop: {}", rank, node.cpu, node.nic, node.size);
                break;
            case OP_SEND:
                if (print)
                    goalx::println("init {} ({},{}) send to: {}, tag: {}, size: {}", rank, node.cpu,
                            node.nic, node.peer, node.tag, node.size);
                break;
            case OP_RECV:
                if (print)
                    goalx::println("init {} ({},{}) recvs from: {}, tag: {}, size: {}", rank, node.cpu,
                            node.nic, node.peer, node.tag, node.size);
                break;
            default:
                goalx::println("not implemented!");
            }

            push_p(active_queue, node);
        }
        free_ops.clear();
    }

    // the hosts that actually finished something in this round -- a host is
    // added whenever an irequires or requires is satisfied
    std::vector<uint32_t> check_hosts;
    uint32_t lastperc = 0;

    while (!active_queue.empty()) {
        Node elem = pop_p(active_queue);
        check_hosts.clear();

        // the BIG switch on element type that we just found
        switch (elem.type) {
        case OP_LOCOP: {
            if (print)
                goalx::println("[{}] found loclop of length {} - t: {} (CPU: {})", elem.rank, elem.size,
                        elem.time, elem.cpu);
            if (nexto[elem.rank][elem.cpu] <= elem.time) {
                // check if OS Noise occurred
                btime_t noise = osnoise.get_noise(elem.rank, elem.time, elem.time + elem.size);
                nexto[elem.rank][elem.cpu] = elem.time + elem.size + noise;
                // satisfy irequires and requires
                started_p(parser, elem.rank, elem.offset);
                done_p(parser, elem.rank, elem.offset);
                check_hosts.push_back(elem.rank);
                // add to timeline
                tlviz.add_loclop(elem.rank, elem.time, elem.time + elem.size, elem.cpu);
            } else {
                if (print) goalx::println("-- locop local o not available -- reinserting");
                elem.time = nexto[elem.rank][elem.cpu];
                push_p(active_queue, elem);
            }
        } break;

        case OP_SEND: { // a send op
            if (print)
                goalx::println("[{}] found send to {} - t: {} (CPU: {})", elem.rank, elem.peer, elem.time,
                        elem.cpu);

            if (std::max(nexto[elem.rank][elem.cpu], nextgs[elem.rank][elem.nic]) <=
                elem.time) { // local o,g available!
                if (print) goalx::println("-- satisfy local irequires");
                started_p(parser, elem.rank, elem.offset);
                check_hosts.push_back(elem.rank);

                // check if OS Noise occurred
                btime_t noise = osnoise.get_noise(elem.rank, elem.time, elem.time + o);
                nexto[elem.rank][elem.cpu] = elem.time + o + (elem.size - 1) * O + noise;
                nextgs[elem.rank][elem.nic] =
                    elem.time + g +
                    (elem.size - 1) * G; // TODO: G should be charged in network layer only
                tlviz.add_osend(elem.rank, elem.time, elem.time + o + (elem.size - 1) * O,
                                elem.cpu);
                tlviz.add_noise(elem.rank, elem.time + o + (elem.size - 1) * O,
                                elem.time + o + (elem.size - 1) * O + noise, elem.cpu);

                // insert packet into network layer
                net.insert(elem.time, elem.rank, elem.peer, elem.size, &elem.handle);

                // From here on elem is the message: it belongs to the receiver and its peer is the
                // sender. `send` still identifies the send node for the parser.
                const Node send = elem;
                elem.type = OP_MSG;
                elem.rank = send.peer;
                elem.peer = send.rank;
                elem.starttime = elem.time;
                elem.time = elem.time + o +
                            L; // arrival time of first byte only (G will be charged at receiver)
#ifdef STRICT_ORDER
                num_events++;       // MSG is a new event
                elem.ts = aqtime++; // new element in queue
#endif
                if (print)
                    goalx::println("-- [{}] send inserting msg to {}, t: {}", send.rank, elem.rank,
                            elem.time);
                push_p(active_queue, elem);

                if (elem.size <= S) { // eager message
                    if (print)
                        goalx::println("-- [{}] eager -- satisfy local requires at t: {}", send.rank,
                                elem.starttime + o);
                    // satisfy local requires
                    done_p(parser, send.rank, send.offset);
                } else {
                    if (print)
                        goalx::println("-- [{}] start rendezvous message to: {} (offset: {})", send.rank,
                                elem.rank, elem.offset);
                }
            } else { // local o,g unavailable - retry later
                if (print) goalx::println("-- send local o,g not available -- reinserting");
                elem.time = std::max(nexto[elem.rank][elem.cpu], nextgs[elem.rank][elem.nic]);
                push_p(active_queue, elem);
            }
        } break;

        case OP_RECV: {
            if (print)
                goalx::println("[{}] found recv from {} - t: {} (CPU: {})", elem.rank, elem.peer,
                        elem.time, elem.cpu);

            started_p(parser, elem.rank, elem.offset);
            check_hosts.push_back(elem.rank);
            if (print) goalx::println("-- satisfy local irequires");

            // UPDATE the maximum UQ size
            if (args_info.qstat_given) {
                uq_max[elem.rank] =
                    std::max(static_cast<int>(uq[elem.rank].size()), uq_max[elem.rank]);
            }

            ruqelem_t matched_elem;
            // NUMBER of elements that were searched during message matching
            const int match_attempts = match_p(elem, uq[elem.rank], matched_elem, print, true, elem.rank);
            if (match_attempts >= 0) { // found it in local UQ
                if (print) goalx::println("-- found in local UQ");
                if (args_info.qstat_given) {
                    // RECORD match queue statistics
                    uq_matches[elem.rank].emplace_back(match_attempts, elem.time);
                    uq_times[elem.rank].push_back(elem.time - matched_elem.starttime);
                }

                if (elem.size > S) { // rendezvous - free remote request
                    // satisfy remote requires
                    done_p(parser, 
                        matched_elem.src,
                        matched_elem.offset); // this must be the offset of the remote packet!
                    check_hosts.push_back(matched_elem.src);

                    // TODO: uh, this is ugly ... we actually need to set the
                    // time of the remote freed elements to elem.time now :-/
                    // however, there is no simple way to do this :-(
                    // but since we just got the elem with elem.time from the
                    // queue, we can safely set the remote clocks to elem.time
                    // (there is no event < elem.time in the queue) this
                    // manipulation is dangerous, think before you change
                    // anything!
                    // TODO: do we need to add some latency for the ACK to
                    // travel??? -- this can *not* be added here safely!
                    if (nexto[matched_elem.src][elem.cpu] < elem.time)
                        nexto[matched_elem.src][elem.cpu] = elem.time;
                    if (nextgs[matched_elem.src][elem.nic] < elem.time)
                        nextgs[matched_elem.src][elem.nic] = elem.time;

                    if (print)
                        goalx::println("-- satisfy remote requires at host {} (offset: {})", elem.peer,
                                elem.offset);
                    tlviz.add_transmission(elem.rank, matched_elem.src, matched_elem.starttime + o,
                                           elem.time, elem.size, G);
                }
                tlviz.add_orecv(elem.rank, elem.time, elem.time + o, elem.cpu);

                // satisfy local requires
                done_p(parser, elem.rank, elem.offset);
                check_hosts.push_back(elem.rank);
                if (print) goalx::println("-- satisfy local requires");
            } else { // not found in local UQ - add to RQ
                if (args_info.qstat_given) {
                    // RECORD match queue statistics
                    uq_misses[elem.rank].emplace_back(static_cast<int>(uq[elem.rank].size()),
                                                      elem.time);
                }
                if (print) goalx::println("-- not found in local UQ -- add to RQ");
                ruqelem_t nelem{};
                nelem.size = elem.size;
                nelem.src = elem.peer;
                nelem.tag = elem.tag;
                nelem.offset = elem.offset;
                enqueue_p(rq[elem.rank], nelem, false, elem.rank);
            }
        } break;

        case OP_MSG: {
            if (print)
                goalx::println("[{}] found msg from {}, t: {} (CPU: {})", elem.rank, elem.peer, elem.time,
                        elem.cpu);
            const uint64_t earliestfinish =
                net.query(elem.starttime, elem.time, elem.peer, elem.rank, elem.size, &elem.handle);
            if (earliestfinish <= elem.time /* msg made it through network */ &&
                std::max(nexto[elem.rank][elem.cpu], nextgr[elem.rank][elem.nic]) <=
                    elem.time /* local o,g available! */) {
                if (print)
                    goalx::println("-- msg o,g available (nexto: {}, nextgr: {})",
                            nexto[elem.rank][elem.cpu], nextgr[elem.rank][elem.nic]);
                // check if OS Noise occurred
                btime_t noise = osnoise.get_noise(elem.rank, elem.time, elem.time + o);
                nexto[elem.rank][elem.cpu] =
                    elem.time + o + noise +
                    std::max((elem.size - 1) * O,
                             (elem.size - 1) * G) /* message is only received after G is charged !!
                                                     TODO: consuming o seems a bit odd in the LogGP
                                                     model but well in practice */
                    ;
                nextgr[elem.rank][elem.nic] = elem.time + g + (elem.size - 1) * G;

                // UPDATE the maximum RQ size
                if (args_info.qstat_given) {
                    rq_max[elem.rank] =
                        std::max(static_cast<int>(rq[elem.rank].size()), rq_max[elem.rank]);
                }

                ruqelem_t matched_elem;
                // NUMBER of elements that were searched during message matching
                const int match_attempts = match_p(elem, rq[elem.rank], matched_elem, print, false, elem.rank);
                if (match_attempts >= 0) { // found it in RQ
                    if (args_info.qstat_given) {
                        // RECORD match queue statistics
                        rq_matches[elem.rank].emplace_back(match_attempts, elem.time);
                        /* Amount of time spent in queue */
                        rq_times[elem.rank].push_back(elem.time - matched_elem.starttime);
                    }

                    if (print) goalx::println("-- found in RQ");
                    if (elem.size > S) { // rendezvous - free remote request
                        // satisfy remote requires: the send node on the sender
                        done_p(parser, elem.peer, elem.offset);
                        check_hosts.push_back(elem.peer);
                        // see the comment on the same manipulation in OP_RECV
                        if (nexto[elem.peer][elem.cpu] < elem.time)
                            nexto[elem.peer][elem.cpu] = elem.time;
                        if (nextgs[elem.peer][elem.nic] < elem.time)
                            nextgs[elem.peer][elem.nic] = elem.time;

                        if (print) goalx::println("-- satisfy remote requires on host {}", elem.peer);
                    }
                    tlviz.add_transmission(elem.peer, elem.rank, elem.starttime + o, elem.time,
                                           elem.size, G);
                    tlviz.add_orecv(
                        elem.rank, elem.time + (elem.size - 1) * G - (elem.size - 1) * O,
                        elem.time + o + std::max((elem.size - 1) * O, (elem.size - 1) * G),
                        elem.cpu);
                    tlviz.add_noise(
                        elem.rank,
                        elem.time + o + std::max((elem.size - 1) * O, (elem.size - 1) * G),
                        elem.time + o + noise + std::max((elem.size - 1) * O, (elem.size - 1) * G),
                        elem.cpu);
                    // satisfy local requires: the matched receive node on this rank
                    done_p(parser, elem.rank, matched_elem.offset);
                    check_hosts.push_back(elem.rank);
                } else { // not in RQ
                    if (args_info.qstat_given) {
                        // RECORD match queue statistics
                        rq_misses[elem.rank].emplace_back(static_cast<int>(rq[elem.rank].size()),
                                                          elem.time);
                    }

                    if (print) goalx::println("-- not found in RQ - add to UQ");
                    ruqelem_t nelem{};
                    nelem.size = elem.size;
                    nelem.src = elem.peer;
                    nelem.tag = elem.tag;
                    nelem.offset = elem.offset;
                    nelem.starttime = elem.time; // when it was started
                    enqueue_p(uq[elem.rank], nelem, true, elem.rank);
                }
            } else {
                elem.time =
                    std::max(std::max(nexto[elem.rank][elem.cpu], nextgr[elem.rank][elem.nic]),
                             earliestfinish);
                if (print) goalx::println("-- msg o,g not available -- reinserting");
                push_p(active_queue, elem);
            }
        } break;

        default:
            goalx::println("not supported");
            break;
        }

        // do only ask hosts that actually completed something in this round!
        std::sort(check_hosts.begin(), check_hosts.end());
        check_hosts.erase(std::unique(check_hosts.begin(), check_hosts.end()), check_hosts.end());

        for (uint32_t rank : check_hosts) {
            executable_p(parser, free_ops, rank);
            // ensure that the free ops are ordered by type
            std::sort(free_ops.begin(), free_ops.end(), gnp_op_comp_func());

            // walk all new free operations and throw them in the queue
            for (Node& node : free_ops) {
#ifdef STRICT_ORDER
                node.ts = aqtime++;
#endif
                switch (node.type) {
                case OP_LOCOP:
                    node.time = nexto[rank][node.cpu];
                    if (print)
                        goalx::println("{} ({},{}) loclop: {}, time: {}, offset: {}", rank, node.cpu,
                                node.nic, node.size, node.time, node.offset);
                    break;
                case OP_SEND:
                    node.time = std::max(nexto[rank][node.cpu], nextgs[rank][node.nic]);
                    if (print)
                        goalx::println("{} ({},{}) send to: {}, tag: {}, size: {}, time: {}, offset: {}",
                                rank, node.cpu, node.nic, node.peer, node.tag, node.size,
                                node.time, node.offset);
                    break;
                case OP_RECV:
                    node.time = nexto[rank][node.cpu];
                    if (print)
                        goalx::println(
                            "{} ({},{}) recvs from: {}, tag: {}, size: {}, time: {}, offset: {}",
                            rank, node.cpu, node.nic, node.peer, node.tag, node.size, node.time,
                            node.offset);
                    break;
                default:
                    goalx::println("not implemented!");
                }

                push_p(active_queue, node);
            }
            free_ops.clear();
        }

#ifdef STRICT_ORDER
        if (args_info.progress_given && num_events / 100 * lastperc < aqtime) {
            goalx::print("progress: {} % ({}) ", lastperc, aqtime);
            lastperc++;
            std::size_t maxrq = 0, maxuq = 0;
            for (const ruq_t& q : rq) maxrq = std::max(maxrq, q.size());
            for (const ruq_t& q : uq) maxuq = std::max(maxuq, q.size());
            goalx::println("[sizes: aq: {} max rq: {} max uq: {}]", active_queue.size(), maxrq, maxuq);
        }
#endif
    }

    prof::loop_end();
    const double sim_s = since(tsim);
    prof::snapshot_memory(true);

#ifndef STRICT_ORDER
    btime_t aqtime = 0;
#endif
    // a rank finishes when the last of its CPUs becomes free
    const auto finish_time = [&nexto](uint32_t rank) {
        return *std::max_element(nexto[rank].begin(), nexto[rank].end());
    };

    goalx::println("PERFORMANCE: Processes: {} \t Events: {} \t Time: {:.6f} s \t Speed: {:.2f} ev/s",
            num_ranks, aqtime, sim_s, static_cast<double>(aqtime) / sim_s);
    if (args_info.timing_given) {
        goalx::println("TIMING: decoder={} build={} load_s={:.6f} header_s={:.6f} validate_s={:.6f} "
                "decoder_init_s={:.6f} counters_s={:.6f} sim_s={:.6f} events={}",
                decoder.name(), t.build, load_s, timing.header_s, timing.validate_s,
                timing.decoder_init_s, timing.counters_s, sim_s, aqtime);
        prof::print(sim_s, parser.num_nodes());
    }
    if (args_info.emit_results_given) {
        btime_t max_finish = 0;
        for (uint32_t i = 0; i < num_ranks; i++) max_finish = std::max(max_finish, finish_time(i));
        emit_results(args_info.emit_results_arg, t, decoder.name(), timing, sim_s, aqtime,
                     max_finish);
    }

    // check if all queues are empty!!
    bool ok = true;
#ifdef LIST_MATCH
    for (uint32_t i = 0; i < num_ranks; i++) {
        if (!uq[i].empty()) {
            goalx::println("unexpected queue on host {} contains {} elements!", i, uq[i].size());
            for (const ruqelem_t& e : uq[i]) goalx::println(" src: {}, tag: {}", e.src, e.tag);
            ok = false;
        }
        if (!rq[i].empty()) {
            goalx::println("receive queue on host {} contains {} elements!", i, rq[i].size());
            for (const ruqelem_t& e : rq[i]) goalx::println(" src: {}, tag: {}", e.src, e.tag);
            ok = false;
        }
    }
#endif

    if (ok) {
        if (num_ranks <= 16 && !args_info.batchmode_given) { // print all hosts
            goalx::println("Times: ");
            for (uint32_t i = 0; i < num_ranks; i++) goalx::println("Host {}: {}", i, finish_time(i));
        } else { // print only maximum
            btime_t max = 0;
            uint32_t host = 0;
            for (uint32_t i = 0; i < num_ranks; i++) { // find maximum end time
                const btime_t cur = finish_time(i);
                if (cur > max) {
                    host = i;
                    max = cur;
                }
            }
            goalx::println("Maximum finishing time at host {}: {} ({:g} s)", host, max,
                    static_cast<double>(max) / 1e9);
        }

        // WRITE match queue statistics
        if (args_info.qstat_given) {
            // one line per rank: the maximum queue depth
            const auto write_max = [&args_info](const char* name,
                                                const std::vector<int>& per_rank) {
                const std::string filename = goalx::format("{}-{}", args_info.qstat_arg, name);
                std::ofstream file(filename);
                if (!file.is_open()) {
                    goalx::println(stderr, "Can't open {} data file ({})", name, filename);
                    return;
                }
                for (int n : per_rank) goalx::println(file, "{}", n);
            };
            // one line per rank: "<elements searched>,<time>" for each search
            const auto write_searches =
                [&args_info](const char* name,
                             const std::vector<std::vector<std::pair<int, btime_t>>>& per_rank) {
                    const std::string filename = goalx::format("{}-{}", args_info.qstat_arg, name);
                    std::ofstream file(filename);
                    if (!file.is_open()) {
                        goalx::println(stderr, "Can't open {} data file ({})", name, filename);
                        return;
                    }
                    for (const auto& searches : per_rank) {
                        for (const auto& [depth, time] : searches)
                            goalx::print(file, "{},{} ", depth, time);
                        goalx::println(file, "");
                    }
                };

            write_max("rq-max.data", rq_max);          // maximum RQ depth
            write_max("uq-max.data", uq_max);          // maximum UQ depth
            write_searches("rq-hit.data", rq_matches); // RQ depth searched per successful search
            write_searches("uq-hit.data", uq_matches); // UQ depth searched per successful search
            write_searches("rq-miss.data", rq_misses); // RQ length per unsuccessful search
            write_searches("uq-miss.data", uq_misses); // UQ length per unsuccessful search
        }
    }

    return 0;
}

/* --print-schema, --bench-decode or the simulation, with the decoder chosen at run time */
template <goalx::Decoder D>
int run(gengetopt_args_info& args, const TraceInfo& t, const D& decoder, const LoadTiming& timing) {
    if (args.print_schema_given) {
        t.fm.schema().print(stdout, t.fm.num_ranks(), t.max_cpu, t.max_nic);
        return 0;
    }
    if (args.bench_decode_given) {
        if (args.bench_inline_given) {
            goalx::println(stderr, "Error: --bench-inline is available only for the interp and fixed "
                            "decoders");
            return EXIT_FAILURE;
        }
        return bench_decode(args, t, decoder, "");
    }
    return simulate(args, t, decoder, timing);
}

} // namespace

int main(int argc, char** argv) {
    gengetopt_args_info args_info;
    if (cmdline_parser(argc, argv, &args_info) != 0) {
        goalx::println(stderr, "Couldn't parse command line arguments!");
        return EXIT_FAILURE;
    }

#ifdef __OPTIMIZE__
    const char* build = "optimized";
#else
    const char* build = "debug";
#endif

    std::vector<Requirement> reqs;
    {
        std::string err;
        if (!parse_requirements(args_info.require_arg, &reqs, &err)) {
            goalx::println(stderr, "Invalid --require: {}", err);
            return EXIT_FAILURE;
        }
    }
    // simulator features that need fields of the trace
    if (args_info.cpu_from_given) reqs.push_back({args_info.cpu_from_arg, 1, "--cpu-from"});
    if (args_info.nic_from_given) reqs.push_back({args_info.nic_from_arg, 1, "--nic-from"});

    LoadTiming timing;
    timing.start = Clock::now();
    goalx::GoalxFileManager fm{args_info.filename_arg};
    timing.header_s = since(timing.start);
    if (args_info.save_mem_given) goalx::println("--save-mem has no effect: traces are mapped read-only");

    // what the trace must provide; required custom fields become get_custom slots, in order
    const auto t_validate = Clock::now();
    const Schema& schema = fm.schema();
    std::string err;
    if (!validate_schema(schema, reqs, fm.num_ranks(), fm.max_cpu(), fm.max_nic(), &err)) {
        fm.fail(err);
    }
    std::vector<std::string> custom;
    for (const Requirement& r : reqs) {
        const FieldDesc* f = schema.find(r.name);
        if (f != nullptr && f->kind == FK_CUSTOM &&
            std::find(custom.begin(), custom.end(), r.name) == custom.end()) {
            custom.push_back(r.name);
        }
    }
    TraceInfo info{fm, fm.max_cpu(), fm.max_nic(), build};
    // --cpu-from / --nic-from: the custom field's largest value sizes the per-CPU / per-NIC state
    const auto resource = [&](bool nic, const char* field, const char* needed_by) {
        const FieldDesc* f = schema.find(field);
        const auto slot = std::find(custom.begin(), custom.end(), field);
        if (f == nullptr || f->kind != FK_CUSTOM || slot == custom.end()) {
            fm.fail(std::string("'") + field + "' is not a custom field of this trace (needed by " +
                    needed_by + ")");
        }
        if (f->max_value > 255) {
            fm.fail("field '" + std::string(field) + "' has values up to " +
                    std::to_string(f->max_value) +
                    ", this simulator supports at most 255 (needed by " + needed_by + ")");
        }
        (nic ? info.max_nic : info.max_cpu) = static_cast<uint32_t>(f->max_value);
        return static_cast<int>(slot - custom.begin());
    };
    const int cpu_slot =
        args_info.cpu_from_given ? resource(false, args_info.cpu_from_arg, "--cpu-from") : -1;
    const int nic_slot =
        args_info.nic_from_given ? resource(true, args_info.nic_from_arg, "--nic-from") : -1;

    // the template decoder: the reads are generated from NodeSpec<SimulatorNodeProperties>
    if (std::strcmp(args_info.decoder_arg, "generic") == 0) {
        if (args_info.record_calls_given) fm.fail("--record-calls needs a table decoder, not generic");
        if (cpu_slot >= 0 || nic_slot >= 0) fm.fail("--cpu-from and --nic-from need a table decoder, not generic");
        timing.validate_s = since(t_validate);
        const auto t_decoder = Clock::now();
        auto decoder = MyDecoder::create(schema);
        if (!decoder.has_value()) fm.fail(decoder.error());
        timing.decoder_init_s = since(t_decoder);
        return run(args_info, info, *decoder, timing);
    }
    timing.validate_s = since(t_validate);

    // the C decoder table: interp, interp-generic, fixed, free, registered ones, plugin:<path.so>
    const auto t_decoder = Clock::now();
    auto decoder = goalx::TableDecoder<SimulatorNodeProperties>::create(
        fm, args_info.decoder_arg, custom,
        args_info.record_calls_given ? args_info.record_calls_arg : nullptr, &err);
    if (decoder == nullptr) fm.fail(err);
    decoder->set_resource_slot(false, cpu_slot);
    decoder->set_resource_slot(true, nic_slot);
    timing.decoder_init_s = since(t_decoder);

    if (args_info.bench_decode_given && args_info.bench_inline_given && !args_info.print_schema_given) {
        const char* name = decoder->name();
        if (std::strcmp(name, "fixed") == 0) {
            return bench_decode(args_info, info,
                                goalx::InlineTableDecoder<SimulatorNodeProperties, true>{*decoder},
                                "+inline");
        }
        if (std::strcmp(name, "interp") == 0) {
            return bench_decode(args_info, info,
                                goalx::InlineTableDecoder<SimulatorNodeProperties, false>{*decoder},
                                "+inline");
        }
    }
    return run(args_info, info, *decoder, timing);
}
