// bench_pred.cpp — Experiment 2 (and the timing half of Experiments 3 and 4).
//
// Measures nanoseconds per predecessor query for each structure across a
// range of input sizes.
//
// Five rules are being obeyed here, and each of them exists because ignoring
// it produces a wrong number:
//
//   1. NOTHING IS OPTIMISED AWAY. Every query result is folded into a
//      checksum that is printed. The warm-up result is written to a
//      volatile, so the warm-up pass cannot be deleted either.
//   2. QUERIES ARE PRE-GENERATED. Random number generation inside the timed
//      region measures the random number generator.
//   3. EACH SIZE IS MEASURED MANY TIMES AND THE MEDIAN REPORTED. A mean is
//      dragged around by any single interrupted run; a median is not.
//   4. A WARM-UP PASS RUNS FIRST AND IS DISCARDED, so the first-touch page
//      faults and the cold instruction cache are not charged to the result.
//   5. THE ORDER OF STRUCTURES IS SHUFFLED ON EVERY REPETITION (unless
//      `blocked` is asked for), so no structure always runs straight after
//      the same neighbour's cache state.
//
// Two modes:
//
//   tput  queries are independent, so the CPU overlaps several at once.
//         This measures THROUGHPUT: how many queries per second.
//   lat   each query is made to depend on the previous answer (XOR with a
//         zero the compiler cannot prove is zero). The CPU must finish one
//         query before starting the next. This measures LATENCY, which is
//         what the dependency-chain argument in the manual (Part II.2) is
//         actually about. Query values and checksums are identical to tput.
//
// On a hybrid CPU (performance + efficiency cores) always pin to a known
// performance core; an unpinned run can migrate between core types mid-run.
//
// Output: CSV on stdout, one row per (structure, n, repetition):
//   structure,n,rep,ns_per_query,checksum
// Configuration is printed to stderr.
//
// Run:   ./build/bench_pred [reps=15] [max_log=22] [cpu=-1] [tput|lat]
//                           [shuffled|blocked] [structures=all|name,name,...]
//                           [seed=20260909] [uniform|clustered]
#include "structures.hpp"
#include "splus_tree.hpp"
#include "radix_jump.hpp"
#include "spline_index.hpp"
#include "cluster_jump.hpp"
#include "learned_indexes.hpp"
#include "sosd_rivals.hpp"
#include "rmi_index.hpp"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <random>
#include <string>
#include <vector>
#if defined(_WIN32)
#include <windows.h>
#elif defined(__linux__)
#include <sched.h>
#endif

using namespace ft;

static volatile u64 g_sink;       // warm-up results land here
static volatile u64 g_zero = 0;   // a zero the optimiser cannot see through

static bool pin_to_cpu(int cpu) {
#if defined(_WIN32)
    return SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR(1) << cpu) != 0;
#elif defined(__linux__)
    cpu_set_t set; CPU_ZERO(&set); CPU_SET(cpu, &set);
    return sched_setaffinity(0, sizeof(set), &set) == 0;
#else
    (void)cpu; return false;
#endif
}

// Draw, sort, drop duplicates, top up. With no duplicate draws (probability
// about n^2 / 2^65) this consumes exactly the same random numbers as the
// earlier std::set version, so the key sets are identical, but it is far
// faster at n = 2^25.
//
// clustered: 64 random centres, every key within 2^32 above one of them. Most
// of the 64-bit range is empty and the keys sit in dense clumps. This is the
// case built to defeat RadixJump's table (see radix_jump.hpp). Queries are
// drawn the same way, so they land inside the clumps as well; uniform queries
// against clumped keys would mostly fall in the empty space and be trivial.
// With centre == nullptr, draw() is one plain rng() call, as before.
//
// nested: clumps inside clumps. 64 clusters, each 2^40 wide; inside each, 64
// sub-clusters, each 2^20 wide. Built to defeat ClusterJump, which rescales
// its table for clusters at one scale only (see cluster_jump.hpp).
static u64 draw(std::mt19937_64& rng, const u64* centre, const u64* sub = nullptr) {
    u64 x = rng();
    if (sub) return centre[x & 63] | sub[x & 4095] | (x >> 44);
    return centre ? (centre[x & 63] | (x >> 32)) : x;
}

static std::vector<u64> make_sorted_keys(std::size_t n, std::mt19937_64& rng,
                                         const u64* centre = nullptr, const u64* sub = nullptr) {
    std::vector<u64> v;
    v.reserve(n);
    while (v.size() < n) {
        while (v.size() < n) v.push_back(draw(rng, centre, sub));
        std::sort(v.begin(), v.end());
        v.erase(std::unique(v.begin(), v.end()), v.end());
    }
    return v;
}

// A SOSD dataset file: uint64 count, then the keys. Returned sorted, no
// duplicates (some SOSD sets repeat keys; predecessor needs distinct ones).
static std::vector<u64> load_sosd(const char* path) {
    std::vector<u64> v;
    FILE* f = std::fopen(path, "rb");
    if (!f) return v;
    u64 count = 0;
    if (std::fread(&count, sizeof count, 1, f) == 1) {
        v.resize(count);
        v.resize(std::fread(v.data(), sizeof(u64), count, f));
    }
    std::fclose(f);
    std::sort(v.begin(), v.end());
    v.erase(std::unique(v.begin(), v.end()), v.end());
    return v;
}

// n distinct keys sampled at random from a dataset, sorted.
static std::vector<u64> sample_keys(const std::vector<u64>& data, std::size_t n, std::mt19937_64& rng) {
    std::vector<u64> v;
    v.reserve(n);
    while (v.size() < n) {
        while (v.size() < n) v.push_back(data[rng() % data.size()]);
        std::sort(v.begin(), v.end());
        v.erase(std::unique(v.begin(), v.end()), v.end());
    }
    return v;
}

template <typename S>
static void warm(const S& st, const std::vector<u64>& queries) {
    u64 sink = 0;
    for (u64 q : queries) { u64 o = 0; if (st.predecessor(q, o)) sink ^= o; }
    g_sink = sink;
}

// One timed pass. Returns ns per query; the checksum goes out via `checksum`.
//
// The checksum is accumulated in a local and written out once, after the
// clock stops, so nothing is stored through a reference inside the timed
// loop. (This was first suspected, wrongly, of slowing the branch-free
// B-tree in this harness; the real cause was g++ declining to vectorise its
// scan here. See the comment on BTree::node_rank in structures.hpp.)
template <typename S>
static double time_once(const S& st, const std::vector<u64>& queries,
                        bool latency, u64& checksum) {
    u64 cs = 0;
    auto t0 = std::chrono::steady_clock::now();
    if (!latency) {
        for (u64 q : queries) {
            u64 o = 0;
            if (st.predecessor(q, o)) cs ^= o;
        }
    } else {
        const u64 z = g_zero;
        u64 dep = 0;
        for (u64 q0 : queries) {
            u64 o = 0;
            bool hit = st.predecessor(q0 ^ dep, o);
            if (hit) cs ^= o;
            dep = (o + hit) & z;          // always 0, but only at run time
        }
    }
    auto t1 = std::chrono::steady_clock::now();
    checksum = cs;
    return std::chrono::duration<double, std::nano>(t1 - t0).count()
           / (double)queries.size();
}

// One structure under test: how to build it, warm it and time it.
struct Entry {
    const char* name;
    std::function<void(const std::vector<u64>&)> build;
    std::function<void(const std::vector<u64>&)> warm;
    std::function<double(const std::vector<u64>&, bool, u64&)> time;
    std::function<void()> release;
};

template <typename S>
static Entry make_entry(const char* name) {
    auto p = std::make_shared<std::unique_ptr<S>>();
    return Entry{
        name,
        [p](const std::vector<u64>& keys) { *p = std::make_unique<S>(); (*p)->build(keys); },
        [p](const std::vector<u64>& q) { warm(**p, q); },
        [p](const std::vector<u64>& q, bool lat, u64& cs) { return time_once(**p, q, lat, cs); },
        [p]() { p->reset(); },
    };
}

int main(int argc, char** argv) {
    int reps    = (argc > 1) ? std::atoi(argv[1]) : 15;
    int max_log = (argc > 2) ? std::atoi(argv[2]) : 22;
    int cpu     = (argc > 3) ? std::atoi(argv[3]) : -1;
    bool latency = (argc > 4) && std::strcmp(argv[4], "lat") == 0;
    bool blocked = (argc > 5) && std::strcmp(argv[5], "blocked") == 0;
    std::string only = (argc > 6) ? argv[6] : "all";
    // The seed fixes the key sets and queries. Different seeds give
    // independent key sets; 20260909 reproduces every earlier campaign.
    unsigned long long seed = (argc > 7) ? std::strtoull(argv[7], nullptr, 10) : 20260909ull;
    bool clustered = (argc > 8) && std::strcmp(argv[8], "clustered") == 0;
    bool nested = (argc > 8) && std::strcmp(argv[8], "nested") == 0;
    // file:<path> — real keys from a SOSD-format file (a uint64 count, then
    // that many uint64 keys). Each size samples its keys from the file.
    std::vector<u64> dataset;
    if (argc > 8 && std::strncmp(argv[8], "file:", 5) == 0) {
        dataset = load_sosd(argv[8] + 5);
        if (dataset.empty()) { std::fprintf(stderr, "could not read %s\n", argv[8] + 5); return 2; }
    }
    std::size_t nq = 1u << 16;

    std::vector<Entry> all = {
        make_entry<SortedArray>("sorted_array"),
        make_entry<BTree8>("btree8"),
        make_entry<BTree8BL>("btree8_bl"),
        make_entry<BTree8A64>("btree8_a64"),
        make_entry<BTree8BLA64>("btree8_bl_a64"),
        make_entry<BTree16BLA64>("btree16_bl_a64"),
        make_entry<Fusion8>("fusion8"),
        make_entry<Fusion8BF>("fusion8_bf"),
        make_entry<Fusion8C>("fusion8_c"),
        make_entry<Fusion16W>("fusion16_w"),
        make_entry<SPlus8>("splus8"),
        make_entry<SPlus16>("splus16"),
        make_entry<RadixJump>("radixjump"),
        make_entry<Spline8>("spline8"),
        make_entry<Spline16>("spline16"),
        make_entry<Spline32>("spline32"),
        make_entry<ClusterJump>("clusterjump"),
        make_entry<RS18E8>("rs18_e8"),
        make_entry<RS18E16>("rs18_e16"),
        make_entry<RS18E32>("rs18_e32"),
        make_entry<RS22E8>("rs22_e8"),
        make_entry<RS22E16>("rs22_e16"),
        make_entry<RS22E32>("rs22_e32"),
        make_entry<PGM16>("pgm16"),
        make_entry<PGM32>("pgm32"),
        make_entry<PGM64>("pgm64"),
        make_entry<PGM128>("pgm128"),
        make_entry<CHT64E16>("cht64_e16"),
        make_entry<CHT64E32>("cht64_e32"),
        make_entry<CHT64E64>("cht64_e64"),
        make_entry<CHT64E128>("cht64_e128"),
        make_entry<CHT256E16>("cht256_e16"),
        make_entry<CHT256E32>("cht256_e32"),
        make_entry<CHT256E64>("cht256_e64"),
        make_entry<CHT256E128>("cht256_e128"),
        make_entry<CHT1024E16>("cht1024_e16"),
        make_entry<CHT1024E32>("cht1024_e32"),
        make_entry<CHT1024E64>("cht1024_e64"),
        make_entry<CHT1024E128>("cht1024_e128"),
        // RMI by rank on each dataset's Pareto list (1 = smallest model). Only
        // meaningful at the size its RMIs were trained on (see rmi_index.hpp).
        make_entry<RMIIndex<1>>("rmi_r1"),
        make_entry<RMIIndex<2>>("rmi_r2"),
        make_entry<RMIIndex<3>>("rmi_r3"),
        make_entry<RMIIndex<4>>("rmi_r4"),
        make_entry<RMIIndex<5>>("rmi_r5"),
        make_entry<RMIIndex<6>>("rmi_r6"),
        make_entry<RMIIndex<7>>("rmi_r7"),
        make_entry<RMIIndex<8>>("rmi_r8"),
        make_entry<RMIIndex<9>>("rmi_r9"),
        make_entry<RMIIndex<10>>("rmi_r10"),
    };
    std::vector<Entry> es;
    for (auto& e : all)
        if (only == "all" || ("," + only + ",").find("," + std::string(e.name) + ",") != std::string::npos)
            es.push_back(e);
    if (es.empty()) { std::fprintf(stderr, "no structure matches '%s'\n", only.c_str()); return 2; }

    bool pinned = cpu >= 0 && pin_to_cpu(cpu);
    if (cpu >= 0 && !pinned) std::fprintf(stderr, "warning: could not pin to cpu %d\n", cpu);
#ifdef FT_USE_PEXT
    const char* sketch = "pext";
#else
    const char* sketch = "loop";
#endif
#if defined(__clang__)
    const char* compiler = "clang " __clang_version__;
#else
    const char* compiler = "gcc " __VERSION__;
#endif
    // simd=avx2 is the native x86 route; simd=simde means the AVX2 intrinsics
    // were supplied by SIMDe (NEON on ARM). See include/simd_compat.hpp.
    const char* simd = FT_NATIVE_AVX2 ? "avx2" : "simde";
    std::fprintf(stderr, "mode=%s order=%s cpu=%d pinned=%d sketch=%s simd=%s reps=%d max_log=%d structures=%zu seed=%llu keys=%s compiler=%s\n",
                 latency ? "lat" : "tput", blocked ? "blocked" : "shuffled",
                 cpu, pinned ? 1 : 0, sketch, simd, reps, max_log, es.size(), seed,
                 !dataset.empty() ? argv[8] : nested ? "nested" : clustered ? "clustered" : "uniform", compiler);

    std::mt19937_64 rng(seed);
    std::mt19937 order_rng(12345);
    std::printf("structure,n,rep,ns_per_query,checksum\n");

    for (int lg = 8; lg <= max_log; ++lg) {
        std::size_t n = (std::size_t)1 << lg;
        u64 centre[64];
        std::vector<u64> sub;
        if (clustered) for (auto& c : centre) c = rng() & ~0xFFFFFFFFull;
        if (nested) {
            for (auto& c : centre) c = rng() & ~((1ull << 40) - 1);                       // bits 40..63
            sub.resize(4096);
            for (auto& c : sub) c = rng() & (((1ull << 40) - 1) & ~((1ull << 20) - 1));  // bits 20..39
        }
        const u64* cp = (clustered || nested) ? centre : nullptr;
        const u64* sp = nested ? sub.data() : nullptr;
        if (!dataset.empty() && n > dataset.size()) break;   // the file has too few keys
        std::vector<u64> keys = dataset.empty() ? make_sorted_keys(n, rng, cp, sp) : sample_keys(dataset, n, rng);
        // Optional 9th argument dump:<path> writes the largest size's keys in
        // SOSD format (a uint64 count, then the keys), so that structures
        // built by outside tools (RMI) are trained on exactly these keys.
        if (argc > 9 && std::strncmp(argv[9], "dump:", 5) == 0 && lg == max_log) {
            FILE* df = std::fopen(argv[9] + 5, "wb");
            if (!df) { std::fprintf(stderr, "cannot write %s\n", argv[9] + 5); return 2; }
            u64 count = keys.size();
            std::fwrite(&count, sizeof count, 1, df);
            std::fwrite(keys.data(), sizeof(u64), keys.size(), df);
            std::fclose(df);
            std::fprintf(stderr, "wrote %zu keys to %s\n", keys.size(), argv[9] + 5);
        }

        std::vector<u64> queries(nq);
        if (dataset.empty()) {
            for (auto& q : queries) q = draw(rng, cp, sp);
        } else {
            // Real keys: land each query at a random point in a random gap
            // between stored keys (or on the key itself), so queries follow
            // the data's own shape.
            for (auto& q : queries) {
                std::size_t i = rng() % n;
                u64 gap = i + 1 < n ? keys[i + 1] - keys[i] : 1;
                q = keys[i] + rng() % gap;
            }
        }

        for (auto& e : es) e.build(keys);
        for (auto& e : es) e.warm(queries);

        // shuffled: every repetition runs the structures in a fresh random
        //   order (default).
        // blocked:  all repetitions of one structure, then the next — the
        //   original design, in which each structure re-reads its own data.
        std::vector<std::pair<int, int>> plan;   // (rep, structure index)
        std::vector<int> order(es.size());
        for (std::size_t i = 0; i < es.size(); ++i) order[i] = (int)i;
        if (blocked) {
            for (int which : order) for (int rep = 0; rep < reps; ++rep) plan.push_back({rep, which});
        } else {
            for (int rep = 0; rep < reps; ++rep) {
                std::shuffle(order.begin(), order.end(), order_rng);
                for (int which : order) plan.push_back({rep, which});
            }
        }
        for (auto [rep, which] : plan) {
            u64 cs = 0;
            double ns = es[which].time(queries, latency, cs);
            std::printf("%s,%zu,%d,%.4f,%llu\n", es[which].name, n, rep, ns,
                        (unsigned long long)cs);
        }
        std::fflush(stdout);
        for (auto& e : es) e.release();
    }
    return 0;
}
