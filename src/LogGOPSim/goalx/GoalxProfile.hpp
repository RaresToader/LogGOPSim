#pragma once
/*
 * Per-stage profile of the simulation loop, compiled in only with -DGOALX_PROFILE
 * (binary LogGOPSim-profile). Without it every function below is an empty inline, so the
 * normal LogGOPSim binary is unchanged.
 *
 * Stages (time inside the simulate loop):
 *   parser  GetExecutableNodes / MarkNodeAsStarted / MarkNodeAsDone: decoding plus
 *           dependency bookkeeping
 *   match   message matching: match() and enqueue() on the posted/unexpected queues
 *   queue   the active (event) queue: top, pop, push
 *   other   the rest (network model, LogGOPS arithmetic, sorting free ops)
 *
 * Measurement: statistical sampling, as in perf or gprof. Every wrapper only records which
 * stage is running (two stores, no clock read); a timer interrupts the loop GOALX_PROFILE_HZ
 * times per second (default 2000; wall clock, the process is pinned and single-threaded) and
 * counts the current stage. Stage seconds = simulate seconds x the stage's share of the
 * samples. A share p from n samples has a binomial standard error sqrt(p(1-p)/n).
 * Timing every call is not usable: the calls take 20-50 ns and a cycle-counter read costs
 * ~15 ns on GB10, which slowed the run down by up to 2.3x and distorted the shares.
 * Counters are exact (every call), deterministic for a given trace and build.
 */
#include "goalx/GoalxFormat.hpp"

#include <atomic>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

#ifdef GOALX_PROFILE
#include <sys/time.h>
#include <time.h>
#endif

namespace goalx::prof {

enum Stage { PARSER, MATCH, QUEUE, OTHER, NSTAGES };
enum Counter {
    PARSER_CALLS,    // parser calls
    NODES_DECODED,   // nodes that became executable (each node once)
    MATCH_CALLS,     // match() calls
    MATCH_ATTEMPTS,  // list matching: queue elements inspected; hash matching: lookups
    QUEUE_PUSH,
    QUEUE_POP,
    MAX_UQ,          // longest unexpected queue of any rank (elements)
    MAX_RQ,          // longest posted-receive queue of any rank (elements)
    MAX_AQ,          // longest active queue
    NCOUNTERS
};

#ifdef GOALX_PROFILE

struct State {
    volatile std::sig_atomic_t current = OTHER; // the stage running now
    volatile std::sig_atomic_t in_loop = 0;
    volatile std::uint64_t samples[NSTAGES] = {}; // written by the signal handler only
    double hz = 2000;
    std::uint64_t counters[NCOUNTERS] = {};
    std::vector<std::uint64_t> uq_len, rq_len; // per rank
    long long rss_file[2] = {-1, -1}, rss_anon[2] = {-1, -1};
#ifdef __linux__
    timer_t timer{};
#endif
};
inline State state;

struct Scope {
    std::sig_atomic_t prev;
    explicit Scope(Stage s) : prev(state.current) {
        state.current = s;
        std::atomic_signal_fence(std::memory_order_seq_cst); // the work stays after the store
    }
    ~Scope() {
        std::atomic_signal_fence(std::memory_order_seq_cst); // ... and before this one
        state.current = prev;
    }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;
};

inline void on_sample(int) {
    if (state.in_loop) state.samples[state.current] = state.samples[state.current] + 1;
}

inline void init(std::uint32_t num_ranks) {
    state.uq_len.assign(num_ranks, 0);
    state.rq_len.assign(num_ranks, 0);
    if (const char* e = std::getenv("GOALX_PROFILE_HZ")) {
        state.hz = std::strtod(e, nullptr);
        if (!(state.hz > 0 && state.hz <= 1e6)) {
            goalx::println(stderr, "GOALX_PROFILE_HZ must be in (0, 1e6] (got '{}')", e);
            std::exit(EXIT_FAILURE);
        }
    }
}

/* arms a periodic wall-clock timer (Linux: POSIX timer on CLOCK_MONOTONIC, high resolution;
 * elsewhere: setitimer ITIMER_REAL); SA_RESTART so interrupted system calls resume */
inline void loop_begin() {
    struct sigaction sa {};
    sa.sa_handler = on_sample;
    sa.sa_flags = SA_RESTART;
    sigemptyset(&sa.sa_mask);
    const long ns = static_cast<long>(1e9 / state.hz);
#ifdef __linux__
    sigaction(SIGPROF, &sa, nullptr);
    struct sigevent sev {};
    sev.sigev_notify = SIGEV_SIGNAL;
    sev.sigev_signo = SIGPROF;
    timer_create(CLOCK_MONOTONIC, &sev, &state.timer);
    struct itimerspec its {};
    its.it_interval.tv_sec = its.it_value.tv_sec = ns / 1000000000L;
    its.it_interval.tv_nsec = its.it_value.tv_nsec = ns % 1000000000L;
    state.in_loop = 1;
    timer_settime(state.timer, 0, &its, nullptr);
#else
    sigaction(SIGALRM, &sa, nullptr);
    struct itimerval it {};
    it.it_interval.tv_sec = it.it_value.tv_sec = ns / 1000000000L;
    it.it_interval.tv_usec = it.it_value.tv_usec = (ns % 1000000000L) / 1000;
    if (it.it_interval.tv_sec == 0 && it.it_interval.tv_usec == 0) it.it_interval.tv_usec = it.it_value.tv_usec = 1;
    state.in_loop = 1;
    setitimer(ITIMER_REAL, &it, nullptr);
#endif
}

inline void loop_end() {
    state.in_loop = 0;
#ifdef __linux__
    timer_delete(state.timer);
#else
    struct itimerval it {};
    setitimer(ITIMER_REAL, &it, nullptr);
#endif
}

inline void count(Counter c, std::uint64_t n = 1) { state.counters[c] += n; }
inline void max(Counter c, std::uint64_t v) {
    if (v > state.counters[c]) state.counters[c] = v;
}
/* the posted (rq) or unexpected (uq) queue of rank grew (+1) or shrank (-1) */
inline void queue_len(bool unexpected, std::uint32_t rank, int delta) {
    std::uint64_t& l = (unexpected ? state.uq_len : state.rq_len)[rank];
    l += delta;
    max(unexpected ? MAX_UQ : MAX_RQ, l);
}
inline std::uint64_t queue_len(bool unexpected, std::uint32_t rank) {
    return (unexpected ? state.uq_len : state.rq_len)[rank];
}

/* RssFile / RssAnon of this process (bytes) after load (at_end false) or at the end */
inline void snapshot_memory(bool at_end) {
    std::FILE* f = std::fopen("/proc/self/status", "r");
    if (f == nullptr) return; // not Linux: stays -1
    char line[256];
    long long kb;
    while (std::fgets(line, sizeof line, f) != nullptr) {
        if (std::sscanf(line, "RssFile: %lld kB", &kb) == 1) state.rss_file[at_end] = kb * 1024;
        if (std::sscanf(line, "RssAnon: %lld kB", &kb) == 1) state.rss_anon[at_end] = kb * 1024;
    }
    std::fclose(f);
}

inline void print(double sim_s, std::uint64_t nodes) {
    const State& s = state;
    std::uint64_t n[NSTAGES], total = 0;
    for (int i = 0; i < NSTAGES; i++) total += n[i] = s.samples[i];
    double sec[NSTAGES];
    for (int i = 0; i < NSTAGES; i++) sec[i] = total > 0 ? sim_s * n[i] / total : (i == OTHER ? sim_s : 0.0);
    const std::uint64_t* c = s.counters;
    goalx::println("PROFILE: clock=sampling sample_hz={:.0f} samples={} parser_n={} match_n={} queue_n={} other_n={} "
                   "nodes={} parser_s={:.6f} match_s={:.6f} queue_s={:.6f} other_s={:.6f} sim_s={:.6f} "
                   "parser_calls={} nodes_decoded={} match_calls={} match_attempts={} queue_push={} "
                   "queue_pop={} max_uq={} max_rq={} max_aq={} "
                   "rss_file_load={} rss_anon_load={} rss_file_end={} rss_anon_end={}",
                   s.hz, total, n[PARSER], n[MATCH], n[QUEUE], n[OTHER], nodes, sec[PARSER], sec[MATCH],
                   sec[QUEUE], sec[OTHER], sim_s, c[PARSER_CALLS], c[NODES_DECODED], c[MATCH_CALLS],
                   c[MATCH_ATTEMPTS], c[QUEUE_PUSH], c[QUEUE_POP], c[MAX_UQ], c[MAX_RQ], c[MAX_AQ],
                   s.rss_file[0], s.rss_anon[0], s.rss_file[1], s.rss_anon[1]);
}

#else // !GOALX_PROFILE: everything compiles to nothing

struct Scope {
    explicit Scope(Stage) {}
};
inline void init(std::uint32_t) {}
inline void loop_begin() {}
inline void loop_end() {}
inline void count(Counter, std::uint64_t = 1) {}
inline void max(Counter, std::uint64_t) {}
inline void queue_len(bool, std::uint32_t, int) {}
inline std::uint64_t queue_len(bool, std::uint32_t) { return 0; }
inline void snapshot_memory(bool) {}
inline void print(double, std::uint64_t) {}

#endif

} // namespace goalx::prof
