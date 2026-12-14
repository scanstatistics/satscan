//******************************************************************************
#ifndef __HypergeometricProbabilityLookup_H
#define __HypergeometricProbabilityLookup_H
//******************************************************************************
#include "SaTScan.h"
#include "Parameters.h"
#include "MultipleDimensionArrayHandler.h"
#include "SSException.h"
#include <boost/thread/mutex.hpp>
#include <cstdint>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

/** Tuning for the shared on-demand probability cache. These are constants rather than
    parameters on purpose: the budget already adapts to the machine it runs on, and a figure
    a user would have to guess at is worse than one derived from free memory.

    Shards exist only to keep threads off one another's locks; the cache behind them is single
    and shared, so its size does not grow with the thread count.

    Shard count is generous, because the critical section is long rather than frequent: it holds the lock
    across a hash map probe into a structure far too large for the TLB, so a hit costs a DRAM
    access or two and a thread holds some shard's lock a sizeable fraction of the time. Rare
    collisions are therefore expensive ones, a contended mutex costing microseconds where an
    uncontended one costs nanoseconds, so the count is set to make collisions rarer than lock
    traffic alone would suggest. A shard is a couple of hundred bytes, so this is nearly free. */
const unsigned int HG_CACHE_SHARDS_PER_THREAD = 64;
const size_t HG_CACHE_MIN_SHARDS = 1024;
const size_t HG_CACHE_MAX_SHARDS = 8192;
/** Share of free physical memory the cache may claim. The remainder covers what the analysis
    has yet to allocate and whatever else the machine does meanwhile: free memory is sampled
    once, during setup, and never revisited over a run that can last hours. */
const double HG_CACHE_BUDGET_FRACTION = 0.8;
/** Ceiling on entries held by one shard, so the cap arithmetic cannot overflow where free
    memory is very large or size_t is only 32 bits wide. */
const size_t HG_CACHE_MAX_ENTRIES_PER_SHARD = 100000000u;


class HypergeometricProbabilityAccessor; /** forward class declaration */

/** Provides a quick lookup table for the hypergeometric probabilities. */
class HypergeometricProbabilityLookup {
    friend class HypergeometricProbabilityAccessor;

    public:
        const static double PROBABILITY_UNSET;

        struct ProbabilityCacheStatistics {
            size_t C = 0;
            size_t T = 0;
            size_t entries = 0;
            size_t estimatedMemoryBytes = 0;
            /** Per-tier split of estimatedMemoryBytes (currently unused), which they sum
                to. Kept separate because the tiers scale differently: the final tail cache grows
                with the number of distinct (margins, x) pairs, while the margin set cache grows
                with both the number of margin sets and the size of each convolved distribution. */
            size_t tailCacheBytes = 0;
            size_t marginSetCacheBytes = 0;
            size_t dayPmfCacheBytes = 0;
            size_t requests = 0;
            size_t cacheHits = 0;
            size_t cacheMisses = 0;
            size_t invalidRequests = 0;
            /** Miss-side cost of the on-demand path. Each miss evaluates one hypergeometric
                tail as a sum over 'tail terms' in log space, so these measure the work that a
                per-thread cache would duplicate: in the worst case every thread repeats all
                tailEvaluations misses, costing totalTailTerms terms in total. */
            size_t tailEvaluations = 0;
            size_t totalTailTerms = 0;
            size_t maxTailTerms = 0;
            /** The sharded cache and its stop-insert valve. 'races' counts tails two threads
                evaluated at once; 'refused' counts inserts turned away after the valve closed,
                and 'refusedTerms' the work those keys will keep repeating. A run with refused
                at zero never hit the cap, and is the only one whose timings reflect the cache
                working as intended. */
            size_t shards = 0;
            size_t budgetMB = 0;
            size_t shardEntryCap = 0;
            size_t races = 0;
            size_t refused = 0;
            size_t refusedTerms = 0;
        };

        class SpatialCases {
            public:
                typedef std::vector<std::pair<size_t, MinimalGrowthArray<double>>> SpatialCasesData_t;
            private:
                SpatialCasesData_t _probabilities_of_x_at_T;

            public:
                const SpatialCasesData_t & getProbabilitiesOfXAtT() const {
                    return _probabilities_of_x_at_T;
                }
                void addNegativeProbabilitiesFor(size_t idx_T, const std::vector<double>& np);
                double getProbabilityAt(size_t idx_T, size_t x) const {
                    const auto& pair = _probabilities_of_x_at_T[idx_T]; // get probabilities for T
                    return pair.second.getArray()[x - pair.first]; // get probability at x, with consideration of zero base

                }
                double getProbabilityAtChecked(size_t idx_T, size_t x) const {
                    if (!_probabilities_of_x_at_T.size()) 
                        throw prg_error("Out of range, size is zero", "getProbabilityAtChecked");
                    const auto& pair = _probabilities_of_x_at_T.at(idx_T);
                    if (x < pair.first || x >= pair.first + pair.second.size())
                        throw prg_error("Out of range: x = %u, pair.first = %u", "getProbabilityAtChecked", x, pair.first);
                    return pair.second.at(x - pair.first);
                }
        };

        /** Cache key for the on-demand scalar path. The same margins can be queried
            repeatedly while scanning real and simulated clusters. */
        struct ProbabilityKey {
            AreaRateType scanrate;
            count_t T;
            count_t S;
            count_t x;

            bool operator==(const ProbabilityKey& other) const {
                return scanrate == other.scanrate && T == other.T && S == other.S && x == other.x;
            }
        };
        struct ProbabilityKeyHash {
            size_t operator()(const ProbabilityKey& key) const;
        };
        typedef std::unordered_map<ProbabilityKey, double, ProbabilityKeyHash> ProbabilityCache_t;

    protected:
        std::vector<SpatialCases> _spatial_cases; // spatial cases dimension
        mutable std::vector<unsigned int> _T_index; // index mapping for T values

        AreaRateType _scanrate = HIGH;
        bool _use_lookup_table = true;
        /** One slice of the shared on-demand cache, with the lock that guards it. Sharding
            removes the single mutex that serialized every lookup without reintroducing the
            per-thread duplication that a private cache per thread costs: there is still only
            one copy of each entry, so the cache's size is independent of the thread count.

            Counters live here rather than in the accessor because every one of them is already
            touched under this lock, which makes them free. Hits are the exception and are
            counted per thread instead: they are the only counter on the hot path, and writing
            one shared line per request costs more in coherence traffic between cores than the
            whole rest of the lookup. Not cache-line aligned: the struct
            is comfortably larger than a line on its own, so neighbouring shards seldom share
            one, and over-aligned array new is not available on every toolchain this builds on. */
        struct CacheShard {
            mutable boost::mutex mutex;
            mutable ProbabilityCache_t map;
            mutable size_t misses = 0;
            mutable size_t invalid = 0;
            /** Two threads that miss the same key at the same time both evaluate it, because
                the tail is computed with the lock released. Bounded and rare, unlike the
                duplication a per-thread cache incurs by design; a large figure here means too
                few shards, not a flaw in the approach. */
            mutable size_t races = 0;
            /** Inserts turned away once this shard reached its share of the budget, and the
                terms they will therefore re-evaluate on every later request. Together these
                say what the cap cost, which is what tells anyone whether to raise it. */
            mutable size_t refused = 0;
            mutable size_t refused_terms = 0;
            mutable size_t tail_evaluations = 0;
            mutable size_t total_tail_terms = 0;
            mutable size_t max_tail_terms = 0;
        };
        std::unique_ptr<CacheShard[]> _shards;
        size_t _shard_count = 0;
        unsigned int _shard_shift = 0; // how far to shift a mixed hash down for a shard index
        size_t _shard_entry_cap = 0;   // 0 until sized; the stop-insert valve closes at this
        size_t _cache_budget_mb = 0;   // what the valve was sized from, for the report
        /** Hits, counted per thread and merged here when an accessor is destroyed or rebound.
            That merge is the only time this lock is taken during a scan, so the hot path never
            writes a line another core is also writing. */
        mutable boost::mutex _hits_mutex;
        mutable size_t _merged_hits = 0;
        count_t _total_cases = 0;
        /** The case window values, not merely how many. The report estimates what a dense table
            would have cost from these, which needs each T to work out the span calculateHG()
            would fill for it; a count alone cannot say. Small either way: one count_t per
            distinct window. */
        std::set<count_t> _case_windows;

        /** Picks a shard from the TOP bits of a mixed hash. The low bits are left alone so the
            shard's own unordered_map, which buckets on them, still spreads its keys; taking
            both indexes from the same end would pile every key in a shard into few buckets.
            Mixed and shifted as a fixed 64-bit value rather than as size_t, so the index is
            correct whether size_t is 32 or 64 bits wide. */
        size_t shardIndexFor(size_t hash) const {
            uint64_t mixed = static_cast<uint64_t>(hash) * 0x9E3779B97F4A7C15ull;
            return static_cast<size_t>(mixed >> _shard_shift);
        }
        CacheShard& shardFor(size_t hash) const { return _shards[shardIndexFor(hash)]; }
        /** Sizes the shard array and each shard's share of the entry budget. */
        void allocateShards(unsigned int threads, size_t budgetMB);

    public:
        HypergeometricProbabilityLookup() = default;
        HypergeometricProbabilityLookup(const HypergeometricProbabilityLookup& other) {
            throw prg_error("copy constructor not implemented.", "HypergeometricProbabilityLookup");
        }

        std::string reportHypergeometricProbabilityCache() const;
        /** Initializes hypergeometric evaluation for a scan.
            When 'use_lookup_table' is true, this precomputes the dense table of negative tail probabilities.
            Otherwise, this records C and scanrate, then evaluates probabilities on demand (memoized).
            On demand, 'threads' sizes the shard array and 'budgetMB' the stop-insert valve;
            both are ignored when the dense table is used. */
        void calculateHG(
            AreaRateType scanrate, const std::set<count_t>& caseWindows, count_t C, bool use_lookup_table,
            unsigned int threads = 1, size_t budgetMB = 0
        );

        /** Calculates one scalar negative tail probability without using the dense lookup
            table (memoized option). Performs no caching, locking or counting, so concurrent
            calls are safe. Memoization belongs to the sharded cache in getSharedProbabilityFor.
            Sets tailTerms to the number of terms summed, or leaves it zero to report margins
            outside the distribution's support. */
        double computeOnDemandProbability(AreaRateType scanrate, count_t T, count_t S, count_t x, size_t& tailTerms) const;
        /** Memoized on-demand probability, served from the shared sharded cache. Safe to call
            from any thread. The scan path reaches it through HypergeometricProbabilityAccessor
            rather than directly. 'hits' is incremented on a cache hit and belongs to the caller,
            so that the hot path writes no memory shared with another thread. */
        double getSharedProbabilityFor(count_t T, count_t S, count_t x, size_t& hits) const;
        /** Uncached single probability, for diagnostics and the printHG dump. The scan path
            goes through HypergeometricProbabilityAccessor instead, so that no lock is taken
            per lookup. */
        double getOnDemandProbabilityFor(AreaRateType scanrate, count_t T, count_t S, count_t x) const {
            size_t tailTerms = 0;
            return computeOnDemandProbability(scanrate, T, S, x, tailTerms);
        }

        /** Returns the probability at cases windows count, spatial count, and cases in cluster. */
        double getProbabilityForChecked(count_t T, count_t S, count_t x) const {
            if (!_use_lookup_table) return getOnDemandProbabilityFor(_scanrate, T, S, x);
            if (!_spatial_cases.size() || static_cast<size_t>(S) > _spatial_cases.size() - 1U) return PROBABILITY_UNSET;
            return _spatial_cases[S].getProbabilityAtChecked(_T_index.at(T), x);
        }
        /** Returns the probability at cases windows count, spatial count, and cases in cluster.
            The on-demand branch here is uncached and recomputes the tail on every call, so scan
            code must go through HypergeometricProbabilityAccessor rather than this. */
        double getProbabilityFor(count_t T, count_t S, count_t x) const {
            if (!_use_lookup_table) return getOnDemandProbabilityFor(_scanrate, T, S, x);
            return _spatial_cases[S].getProbabilityAt(_T_index[T], x);
        }

        /** Exposed for tests and diagnostics; false means the memoized on-demand path is active. */
        bool isUsingLookupTable() const { return _use_lookup_table; }
        /** Returns the number of memoized on-demand probabilities and an estimated cache footprint. */
        ProbabilityCacheStatistics getProbabilityCacheStatistics() const;
        const SpatialCases& getSpatialCases(size_t S) const {
            return _spatial_cases[S];
        }
        void printHG(const std::set<count_t>& caseWindows) const;
        void clear() {
            _spatial_cases.clear();
            _T_index.clear();
            _total_cases = 0;
            _case_windows.clear();
            _shards.reset();
            _shard_count = 0;
            _shard_shift = 0;
            _shard_entry_cap = 0;
            _cache_budget_mb = 0;
            _merged_hits = 0;
        }
};

/** One thread's handle onto a HypergeometricProbabilityLookup.

    The lookup owns the probability calculation, the dense table and the shared on-demand
    cache; this is the binding between a scanning object and the lookup it reads, and holds
    no cache of its own. An earlier version memoized per thread, which removed the single
    mutex but made the cache's size grow with the thread count: every thread ended up
    computing very nearly the whole key set for itself. Sharding the shared cache removes the
    contention without paying for that duplication.

    Non-copyable so that two scanning objects cannot silently end up bound through the same
    handle; the only mutable member is the local hit counter, but the restriction costs nothing and the multiset
    path already holds these by unique_ptr.
*/
class HypergeometricProbabilityAccessor {
    private:
        const HypergeometricProbabilityLookup * _lookup = 0;
        /** Hits this thread served, merged into the lookup on the way out. Kept here, rather
            than with the other counters in the shard, because it is the only one touched on
            the hot path: incrementing a shared counter on every request means every core
            writing a line the others are also writing, billions of times over a scan. */
        mutable size_t _hits = 0;

    public:
        HypergeometricProbabilityAccessor() = default;
        explicit HypergeometricProbabilityAccessor(const HypergeometricProbabilityLookup& lookup) : _lookup(&lookup) {}
        HypergeometricProbabilityAccessor(const HypergeometricProbabilityAccessor&) = delete;
        HypergeometricProbabilityAccessor& operator=(const HypergeometricProbabilityAccessor&) = delete;
        /** Merges on the way out. Swallows exceptions because a throwing destructor during
            stack unwinding would terminate, and losing a diagnostic counter is the lesser
            harm. Accessors are destroyed when the analysis moves from the real data pass to
            simulations and again at the end, so every hit has merged before the scan reports. */
        ~HypergeometricProbabilityAccessor() { try { flush(); } catch (...) {} }

        /** Associates this handle with a lookup, merging anything held for a previous one. */
        void bind(const HypergeometricProbabilityLookup& lookup) { flush(); _lookup = &lookup; }
        /** Adds this thread's hits to the parent and resets the local count. */
        void flush();
        /** Returns the probability at cases windows count, spatial count, and cases in cluster.
            The dense table is immutable once built, so reading it needs no lock at all; the
            on-demand path takes one shard lock, which getSharedProbabilityFor owns. */
        double getProbabilityFor(count_t T, count_t S, count_t x) const {
            if (_lookup->_use_lookup_table)
                return _lookup->_spatial_cases[S].getProbabilityAt(_lookup->_T_index[T], x);
            return _lookup->getSharedProbabilityFor(T, S, x, _hits);
        }
};
//*****************************************************************************
#endif
