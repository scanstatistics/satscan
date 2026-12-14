//******************************************************************************
#include "SaTScan.h"
#pragma hdrstop
//******************************************************************************
#include "HypergeometricProbabilityLookup.h"
#include "SSException.h"
#include "UtilityFunctions.h"
#include <algorithm>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <limits>
#include <sstream>

namespace {
    // Returns log(choose(n, k)). We use log-combinations so large factorials are
    // never formed directly; lgamma(n + 1) is log(n!).
    double logChoose(count_t n, count_t k) {
        if (k < 0 || k > n) return -std::numeric_limits<double>::infinity();
        return std::lgamma(static_cast<double>(n) + 1.0) -
            std::lgamma(static_cast<double>(k) + 1.0) -
            std::lgamma(static_cast<double>(n - k) + 1.0);
    }
    // Hypergeometric PMF (probability mass function):
    //   P(X=x) = choose(S, x) * choose(C-S, T-x) / choose(C, T)
    // where C is all cases, S is spatial cases, T is window cases, and x is
    // cases that are both spatial and in the time window.
    double logHypergeometricPmf(count_t C, count_t S, count_t T, count_t x) {
        return logChoose(S, x) + logChoose(C - S, T - x) - logChoose(C, T);
    }
    // Index of the largest probability, clamped into [from, to]. The hypergeometric PMF is
    // log-concave and therefore unimodal, so the biggest term in any contiguous range sits
    // either at the distribution's mode or at whichever end of the range is nearer to it.
    count_t hypergeometricMode(count_t C, count_t S, count_t T, count_t from, count_t to) {
        count_t mode = static_cast<count_t>((static_cast<double>(S) + 1.0) *
            (static_cast<double>(T) + 1.0) / (static_cast<double>(C) + 2.0));
        return mode < from ? from : (mode > to ? to : mode);
    }
    // Sums probabilities from X=from through X=to, carrying every term in units of the largest
    // one so nothing overflows and the final logarithm stays well conditioned.
    //
    // Consecutive masses differ by an exact rational factor:
    //     P(k) / P(k-1) = (S-k+1)(T-k+1) / ( k (C-S-T+k) )
    // which is the same recurrence calculateHG() walks to fill the dense table, written here in
    // ordinary rather than log space. Stepping with it costs a few flops per term, where
    // evaluating each PMF independently costs nine lgamma() calls per term.
    //
    // Anchoring at the mode means the terms decrease away from the start in both directions, so
    // a term that underflows to zero guarantees every term beyond it is zero as well. Stopping
    // there discards nothing.
    double logSumExpHypergeometricTail(count_t C, count_t S, count_t T, count_t from, count_t to) {
        if (from > to) return -std::numeric_limits<double>::infinity();
        count_t peak = hypergeometricMode(C, S, T, from, to);
        double logPeak = logHypergeometricPmf(C, S, T, peak);
        if (!std::isfinite(logPeak)) return logPeak;

        double scaledSum = 1.0; // the peak term, expressed in units of itself
        double term = 1.0;
        for (count_t k = peak + 1; k <= to; ++k) { // walk up: P(k) from P(k-1)
            double denominator = static_cast<double>(k) * static_cast<double>(C - S - T + k);
            if (denominator <= 0.0) break;
            term *= (static_cast<double>(S - k + 1) * static_cast<double>(T - k + 1)) / denominator;
            if (term <= 0.0) break;
            scaledSum += term;
        }
        term = 1.0;
        for (count_t k = peak; k > from; --k) { // walk down: P(k-1) from P(k)
            double denominator = static_cast<double>(S - k + 1) * static_cast<double>(T - k + 1);
            if (denominator <= 0.0) break;
            term *= (static_cast<double>(k) * static_cast<double>(C - S - T + k)) / denominator;
            if (term <= 0.0) break;
            scaledSum += term;
        }
        return logPeak + std::log(scaledSum);
    }
    // Adds two log-probabilities and returns log(exp(left) + exp(right)). Used
    // by the dense table so the cumulative tail is accurate before clamping.
    double logAddExp(double left, double right) {
        if (!std::isfinite(left)) return right;
        if (!std::isfinite(right)) return left;
        double maxLogP = std::max(left, right);
        return maxLogP + std::log(std::exp(left - maxLogP) + std::exp(right - maxLogP));
    }
    // Converts a finite log-probability to probability. If the true probability
    // is smaller than double can represent, clamp to denorm_min() so callers see
    // a tiny non-zero probability instead of losing the cluster as zero/unset.
    double probabilityFromLog(double logProbability) {
        if (!std::isfinite(logProbability)) return 0.0;
        double probability = std::exp(logProbability);
        return probability == 0.0 ? std::numeric_limits<double>::denorm_min() : probability;
    }
    // TreeScan stores hypergeometric tail probabilities as negative values.
    // The clamp belongs here, after the complete tail probability is known.
    double negativeProbabilityFromLogTail(double logTail) {
        if (!std::isfinite(logTail)) return HypergeometricProbabilityLookup::PROBABILITY_UNSET;
        return -probabilityFromLog(logTail);
    }
}

const double HypergeometricProbabilityLookup::PROBABILITY_UNSET = -99;

// Macro for accessing natural  log calculations from precomputed vector or standard log function
#define STD_LOG(c) caseLog[(unsigned int)c] // STD_LOG(c) log(static_cast<double>(c))

void HypergeometricProbabilityLookup::calculateHG(
    AreaRateType scanrate, const std::set<count_t>& caseWindows, count_t C, bool use_lookup_table,
    unsigned int threads, size_t budgetMB
) {
    clear();
    _total_cases = C;
    _case_windows = caseWindows;
    _scanrate = scanrate;
    _use_lookup_table = use_lookup_table;
    if (!_use_lookup_table) {
        allocateShards(threads, budgetMB);
        //std::cout << "Using memoized on-demand Hypergeometric probabilities for C=" << C
        //          << ", T=" << caseWindows.size() << ", " << _shard_count << " cache shards, "
        //          << budgetMB << " MB budget" << std::endl;
        return;
    }
    //std::cout << "Calculating Hypergeometric probabilities for C=" << C << ", T=" << caseWindows.size() << std::endl;

    // Precompute natural logarithm values for 0..C to avoid repeated calls to log() function.
    std::vector<double> caseLog(C + 1, 0.0);
    for (size_t t = 1; t < caseLog.size(); ++t) caseLog[t] = log(t);

    auto calc_hg_0 = [&caseLog](count_t C, count_t T, count_t S) { // probability of 0 cases in cylinder, based on hypergeometric distribution
        double hg = STD_LOG(C - S) - STD_LOG(C);
        for (count_t i = 1; i <= T - 1; ++i)
            hg += STD_LOG(C - S - i) - STD_LOG(C - i);
        return hg;
    };
    auto calc_hg_t = [&caseLog](count_t C, count_t T, count_t S) { // probability of x cases in cylinder, based on hypergeometric distribution
        double hg = STD_LOG(T) - STD_LOG(C);
        for (count_t i = 1; i <= C - S - 1; ++i) {
            hg += STD_LOG(T - i) - STD_LOG(C - i);
            if (hg == 0) break;
        }
        return hg;
    };
    if (caseWindows.empty())
        return; // Nothing to precompute without case windows.
    // Find the largest case window value - so we know how large to allocate translation array.
    _T_index.resize(*caseWindows.rbegin() + 1);
    _spatial_cases.resize(C + 1); // create SpatialCases vector for all C
    std::vector<double> negativeProbabilities(C + 1, PROBABILITY_UNSET); // temporary storage for negative probabilities
    size_t i = 0;
    for (auto T : caseWindows) {
        if (!T) continue; // skip T=0, which shouldn't be here anyway
        //std::cout << "Calculating HG for T=" << T << " (" << i + 1 << " of " << vT.size() << ")" << std::endl;
        for (count_t S = 2; S <= C - 2; ++S) {
            std::fill(negativeProbabilities.begin(), negativeProbabilities.end(), PROBABILITY_UNSET);
            count_t min = std::max((count_t)0, S + T - C);
            count_t max = std::min(S, T);
            count_t mean = static_cast<count_t>(ceil((double)S * (double)T / (double)C));
            // hgp[x] is log(P(X=x)); later loops accumulate log tail probabilities.
            std::vector<double> hgp(max + 1, 0);
            if (S + T - C <= 0)
                hgp.front() = calc_hg_0(C, T, S);
            else
                hgp[S + T - C] = calc_hg_t(C, T, S);
            for (count_t x = min + 1; x <= max; ++x)
                hgp[x] = hgp[x - 1] + (STD_LOG(S - x + 1) - STD_LOG(x)) + (STD_LOG(T - x + 1) - STD_LOG(C - S - T + x));
            if (scanrate == HIGH || scanrate == HIGHANDLOW) {
                // For high rates nHG(x|S,T) = negative of the cumulative probability of x or more cases, x>=2. 
                double logTail = hgp[max];
                negativeProbabilities[max] = negativeProbabilityFromLogTail(logTail);
                for (count_t x = max - 1; x >= mean; --x) {
                    logTail = logAddExp(logTail, hgp[x]);
                    negativeProbabilities[x] = negativeProbabilityFromLogTail(logTail);
                }
            }
            if (scanrate == LOW || scanrate == HIGHANDLOW) {
                // For low rates nHG(x|S,T) = negative of the cumulative probability of x or less cases, x >= 0.
                double logTail = hgp[min];
                negativeProbabilities[min] = negativeProbabilityFromLogTail(logTail);
                for (count_t x = min + 1; x <= mean - 1; ++x) {
                    logTail = logAddExp(logTail, hgp[x]);
                    negativeProbabilities[x] = negativeProbabilityFromLogTail(logTail);
                }
            }
            _spatial_cases[S].addNegativeProbabilitiesFor(i, negativeProbabilities);
        }
        _T_index[T] = static_cast<unsigned int>(i); // map T to index in HG table
        ++i;
    }
}

/** Hashes the four values that uniquely identify an on-demand probability result.
    The unordered_map still uses ProbabilityKey::operator== to confirm exact matches;
    this function only needs to spread keys well enough that repeated requests for
    common (scanrate, T, S, x) combinations do not pile into the same buckets. The
    combine expression is the usual boost-style hash_combine step. */
size_t HypergeometricProbabilityLookup::ProbabilityKeyHash::operator()(const ProbabilityKey& key) const {
    size_t seed = 0;
    auto combine = [&seed](size_t value) {
        seed ^= value + 0x9e3779b9 + (seed << 6) + (seed >> 2);
    };
    combine(std::hash<int>()(static_cast<int>(key.scanrate)));
    combine(std::hash<count_t>()(key.T));
    combine(std::hash<count_t>()(key.S));
    combine(std::hash<count_t>()(key.x));
    return seed;
}

/** Calculates the negative tail probability for one observed scalar cluster.
    This path is used when the dense lookup table is not (memoized option). It keeps the
    calculation in log-space until the final return value. Caching is the caller's
    business, so that this can run concurrently without any synchronization.

    High-rate tail: P(X >= x)
    Low-rate tail:  P(X <= x)
    High-or-low chooses the side of the expected value S*T/C. */
double HypergeometricProbabilityLookup::computeOnDemandProbability(AreaRateType scanrate, count_t T, count_t S, count_t x, size_t& tailTerms) const {
    tailTerms = 0; // stays zero to report margins outside the support
    if (!_total_cases || S > _total_cases || T > _total_cases)
        return PROBABILITY_UNSET;

    count_t min = std::max(static_cast<count_t>(0), S + T - _total_cases);
    count_t max = std::min(S, T);
    if (x < min || x > max)
        return PROBABILITY_UNSET;

    bool useHighTail = false;
    bool useLowTail = false;
    switch (scanrate) {
        case LOW: useLowTail = true; break;
        case HIGHANDLOW: { 
            count_t mean = static_cast<count_t>(ceil(static_cast<double>(S) * static_cast<double>(T) / static_cast<double>(_total_cases)));
            useHighTail = x >= mean; 
            useLowTail = x < mean;
        } break;
        case HIGH:
        default: useHighTail = true; break;
    }

    double logTail = -std::numeric_limits<double>::infinity();
    if (useHighTail) {
        tailTerms = static_cast<size_t>(max - x + 1);
        logTail = logSumExpHypergeometricTail(_total_cases, S, T, x, max);
    } else if (useLowTail) {
        tailTerms = static_cast<size_t>(x - min + 1);
        logTail = logSumExpHypergeometricTail(_total_cases, S, T, min, x);
    } else
        return PROBABILITY_UNSET;

    return negativeProbabilityFromLogTail(logTail);
}


/** Sizes the shard array, and each shard's share of the entry budget.

    Sixty-four shards per thread, floored at 1024 and capped at 8192, rounded up to a power of
    two so the index is a shift rather than a modulus. The floor binds at every thread count up
    to sixteen, so a small run still gets 1024 shards rather than the handful the ratio alone
    would give; HG_CACHE_SHARDS_PER_THREAD carries the reasoning for a count that generous.

    The budget arrives already reduced from free physical memory by the caller. Dividing it
    evenly across shards means the valve can be enforced under the lock a thread already
    holds, with no shared counter and no atomics on the miss path. Hashing spreads keys evenly
    enough that shards fill at much the same rate, so they close at much the same time. */
void HypergeometricProbabilityLookup::allocateShards(unsigned int threads, size_t budgetMB) {
    size_t requested = static_cast<size_t>(std::max(1u, threads)) * HG_CACHE_SHARDS_PER_THREAD;
    size_t count = HG_CACHE_MIN_SHARDS;
    while (count < requested && count < HG_CACHE_MAX_SHARDS) count <<= 1;

    _shard_count = count;
    unsigned int log2Count = 0;
    while ((static_cast<size_t>(1) << log2Count) < count) ++log2Count;
    // 64, not sizeof(size_t) * 8: shardIndexFor mixes in a fixed 64-bit type so the index is
    // correct whether size_t is 32 or 64 bits wide.
    _shard_shift = 64U - log2Count;
    _shards.reset(new CacheShard[count]);

    _cache_budget_mb = budgetMB;
    if (!budgetMB) { // no budget given: cache without a ceiling, as this path did before the valve
        _shard_entry_cap = std::numeric_limits<size_t>::max();
        return;
    }
    // Cost of one entry as the statistics report measures it, so the valve and the reported
    // memory figure cannot drift apart.
    const double bytesPerEntry = static_cast<double>(
        sizeof(ProbabilityCache_t::value_type) + 2U * sizeof(void*)
    );
    // In double throughout: budgetMB can exceed what a 32-bit size_t holds once converted.
    double entries = (static_cast<double>(budgetMB) * 1048576.0) / bytesPerEntry;
    double perShard = entries / static_cast<double>(count);
    if (perShard < 0.0) perShard = 0.0;
    if (perShard > static_cast<double>(HG_CACHE_MAX_ENTRIES_PER_SHARD))
        perShard = static_cast<double>(HG_CACHE_MAX_ENTRIES_PER_SHARD);
    _shard_entry_cap = static_cast<size_t>(perShard);
}

/** Memoized on-demand probability, from the cache shared by every thread.

    The tail is evaluated with the shard lock RELEASED. Holding it across a sum of several
    hundred terms would serialize every thread whose key hashes to the same shard behind one
    evaluation, which is the behaviour sharding exists to remove. The cost is that two threads
    missing the same key at the same time both evaluate it; the second insert finds the first
    already there, keeps it, and counts a race. That duplicate is bounded by how many threads
    can be inside one key at once, unlike a per-thread cache, where every thread repeats very
    nearly all of the work by construction.

    Once a shard reaches its share of the budget it stops inserting and serves computed values
    straight through. No eviction: discarding a hot key costs a full re-evaluation, and a
    memoization cache under eviction pressure can thrash. Freezing on arrival order keeps a
    usefully biased set, since the real data pass fills the cache before the replications do
    and its keys are the ones that recur. */
double HypergeometricProbabilityLookup::getSharedProbabilityFor(count_t T, count_t S, count_t x, size_t& hits) const {
    const ProbabilityKey key = { _scanrate, T, S, x };
    const size_t hash = ProbabilityKeyHash()(key);
    CacheShard& shard = shardFor(hash);
    {   boost::mutex::scoped_lock lock(shard.mutex);
        auto found = shard.map.find(key);
        if (found != shard.map.end()) {
            ++hits; // the caller's own counter, so no line shared with another core is written
            return found->second;
        }
    }   // released before the tail evaluation below

    size_t tailTerms = 0;
    double probability = computeOnDemandProbability(_scanrate, T, S, x, tailTerms);

    boost::mutex::scoped_lock lock(shard.mutex);
    if (!tailTerms) { // outside the support: nothing was summed, so there is nothing to keep
        ++shard.invalid;
        return probability;
    }
    ++shard.tail_evaluations;
    shard.total_tail_terms += tailTerms;
    shard.max_tail_terms = std::max(shard.max_tail_terms, tailTerms);
    if (shard.map.size() >= _shard_entry_cap) {
        // Valve closed. Counted with the terms this key will re-evaluate every time it is
        // asked for again, which is what says whether the cap is costing anything.
        ++shard.refused;
        shard.refused_terms += tailTerms;
        return probability;
    }
    if (shard.map.emplace(key, probability).second)
        ++shard.misses;
    else
        ++shard.races;
    return probability;
}

/** Adds this thread's hits to the parent. Taken once per accessor, not once per request, which
    is the whole point of counting them locally. */
void HypergeometricProbabilityAccessor::flush() {
    if (!_lookup || !_hits) return;
    boost::mutex::scoped_lock lock(_lookup->_hits_mutex);
    _lookup->_merged_hits += _hits;
    _hits = 0;
}


void HypergeometricProbabilityLookup::SpatialCases::addNegativeProbabilitiesFor(size_t idx_T, const std::vector<double>& np) {
    // We're expecting idx_T to be added in order, so we can just check the size.
    if (_probabilities_of_x_at_T.size() != idx_T)
        throw prg_error("SpatialCases::addFor: idx_T out of order.", "HypergeometricProbabilityLookup::SpatialCases");
    // Figure out what will be the zero-based index for x.
    size_t zero_base = std::distance(np.begin(), std::find_if_not(np.begin(), np.end(), [](double d){return d == PROBABILITY_UNSET;}));
    // Figure out how big the array will be after removing PROBABILITY_UNSET values.
    auto setnp_front = np.begin();
    for (; setnp_front != np.end(); ) {
        if (*setnp_front != PROBABILITY_UNSET) break;
        ++setnp_front;
    }
    auto in_front = std::distance(np.begin(), setnp_front);
    auto setnp_back = np.rbegin();
    for (; setnp_back != np.rend(); ) {
        if (*setnp_back != PROBABILITY_UNSET) break;
        ++setnp_back;
    }
    auto in_back = std::distance(setnp_back.base(), np.rbegin().base());
    // Emplace the data to the back of vector - which is at index idx_T.
    _probabilities_of_x_at_T.emplace_back(zero_base, MinimalGrowthArray<double>(np.size() - in_front - in_back, PROBABILITY_UNSET));
    auto& data = _probabilities_of_x_at_T.back().second;
    int i = 0;
    for (std::vector<double>::const_iterator it=setnp_front; it != (setnp_front + data.size()); ++it, ++i)
        data[i] = *it;
}

/** Reports on-demand probability cache usage for diagnostics.
    The entry count is exact. The byte count is an estimate because std::unordered_map
    node and allocator overhead are implementation-dependent; it includes the map
    object, bucket array, stored key/value payload, and a small per-node pointer estimate. */
HypergeometricProbabilityLookup::ProbabilityCacheStatistics HypergeometricProbabilityLookup::getProbabilityCacheStatistics() const {
    ProbabilityCacheStatistics statistics;
    statistics.C = _total_cases;
    statistics.T = _case_windows.size();
    statistics.shards = _shard_count;
    statistics.budgetMB = _cache_budget_mb;
    statistics.shardEntryCap = _shard_entry_cap;

    // Walks every shard once, at report time, so the scan itself never maintains a total.
    for (size_t i = 0; i < _shard_count; ++i) {
        const CacheShard& shard = _shards[i];
        boost::mutex::scoped_lock lock(shard.mutex);
        statistics.entries += shard.map.size();
        statistics.estimatedMemoryBytes += sizeof(shard.map) +
            shard.map.bucket_count() * sizeof(void*) +
            shard.map.size() * (sizeof(ProbabilityCache_t::value_type) + 2U * sizeof(void*));
        statistics.cacheMisses += shard.misses;
        statistics.invalidRequests += shard.invalid;
        statistics.races += shard.races;
        statistics.refused += shard.refused;
        statistics.refusedTerms += shard.refused_terms;
        statistics.tailEvaluations += shard.tail_evaluations;
        statistics.totalTailTerms += shard.total_tail_terms;
        statistics.maxTailTerms = std::max(statistics.maxTailTerms, shard.max_tail_terms);
    }
    // Hits are merged from the accessors rather than summed over shards; see _merged_hits.
    {   boost::mutex::scoped_lock lock(_hits_mutex);
        statistics.cacheHits = _merged_hits;
    }
    // Every request ends in exactly one of these, so they sum to the traffic the cache saw.
    statistics.requests = statistics.cacheHits + statistics.cacheMisses +
        statistics.invalidRequests + statistics.races + statistics.refused;
    return statistics;
}


/** Writes HG probabilities to the file HG_lookup.txt (diagnostics). */
void HypergeometricProbabilityLookup::printHG(const std::set<count_t>& caseWindows) const {
    std::ofstream outfile("HG_lookup.txt");
    for (auto T: caseWindows) {
        if (!T) continue;
        outfile << std::endl;
        for (unsigned int S = 2; S < _spatial_cases.size(); ++S) {
            for (unsigned int x = 0; x < _spatial_cases.size(); ++x) {
                double probability = getProbabilityForChecked(T, S, x);
                outfile << std::fixed << std::setprecision(std::numeric_limits<double>::max_digits10);
                if (probability == PROBABILITY_UNSET) {
                    outfile << "T = " << T << ", S = " << S << ", x = " << x << ", HG = " << PROBABILITY_UNSET << " (unset)" << std::endl;
                } else {
                    outfile << "T = " << T << ", S = " << S << ", x = " << x << ", HG = " << probability << " : ";
                    outfile << std::scientific << probability << std::endl;
                }
            }
            outfile << std::endl;
        }
        outfile << std::endl << std::endl;
    }
}

std::string HypergeometricProbabilityLookup::reportHypergeometricProbabilityCache() const {
    const HypergeometricProbabilityLookup::ProbabilityCacheStatistics statistics = getProbabilityCacheStatistics();
    const size_t cacheLookups = statistics.cacheHits + statistics.cacheMisses;
    const char* cacheDescription = "Hypergeometric probability cache";

    std::stringstream buffer;
    buffer << "C=" << statistics.C << ", T=" << statistics.T << std::endl;
    buffer << cacheDescription << ": "
        << statistics.entries << " entries, "
        << (static_cast<double>(statistics.estimatedMemoryBytes) / 1000000.0) << " MB, "
        << statistics.requests << " requests, "
        << statistics.cacheHits << " hits, "
        << statistics.cacheMisses << " misses, "
        << statistics.invalidRequests << " invalid, "
        << (cacheLookups ? static_cast<double>(statistics.cacheHits) / static_cast<double>(cacheLookups) : 0.0) << " hit rate" << std::endl;
    buffer << "Tail evaluations: "
        << statistics.tailEvaluations << " evaluations, "
        << statistics.totalTailTerms << " terms, "
        << (statistics.tailEvaluations ? static_cast<double>(statistics.totalTailTerms) / static_cast<double>(statistics.tailEvaluations) : 0.0) << " mean terms, "
        << statistics.maxTailTerms << " max terms" << std::endl;
    buffer << "Shared cache: "
        << statistics.shards << " shards, "
        << statistics.budgetMB << " MB budget, "
        << statistics.shardEntryCap << " entries per shard, "
        // Races are tails two threads evaluated at once. Small is expected; large means the
        // shard count is too low for this thread count.
        << statistics.races << " races" << std::endl;
    buffer << "Stop-insert valve: "
        << (statistics.refused ? "CLOSED" : "open") << ", "
        << statistics.refused << " inserts refused, "
        // What the cap costs: terms these keys re-evaluate on every later request.
        << statistics.refusedTerms << " terms recomputed" << std::endl;

    // What the dense table would have cost, worked out from C, the case windows and the scan
    // rate rather than by building anything. This is the comparison that decides between the two
    // paths, and without it a single run cannot make it: the cache reports its own size, but the
    // table it chose not to build leaves no trace.
    //
    // The two paths cost very different amounts per probability. A table slot is a bare double,
    // because its position encodes (S, T, x); a cache entry carries the key as data plus node
    // and bucket overhead, several times the payload. So the cache only wins while it holds a
    // small enough fraction of the table, and 'fill' against 'ratio' is where that shows up:
    // ratio above 1 means the table would have been the smaller choice.
    size_t tableRows = 0, tableElements = 0;
    for (auto T : _case_windows) {
        if (!T) continue; // calculateHG() skips T = 0 as well
        for (count_t S = 2; S <= _total_cases - 2; ++S) {
            count_t low = std::max(static_cast<count_t>(0), S + T - _total_cases);
            count_t high = std::min(S, T);
            count_t mean = static_cast<count_t>(ceil(
                static_cast<double>(S) * static_cast<double>(T) / static_cast<double>(_total_cases)));
            // Mirrors the fill branches in calculateHG(): a high tail covers [mean, high], a low
            // tail [low, mean - 1], and high-or-low fills both and so spans the whole support.
            count_t span;
            if (_scanrate == HIGH) span = high >= mean ? high - mean + 1 : 0;
            else if (_scanrate == LOW) span = mean - 1 >= low ? mean - low : 0;
            else span = high >= low ? high - low + 1 : 0;
            ++tableRows; // addNegativeProbabilitiesFor() stores a row even where the span is zero
            tableElements += static_cast<size_t>(span);
        }
    }
    // Priced exactly as the Lookup cost line prices the real table, so that a table-mode run
    // prints the same figure twice and any drift between the two is visible.
    size_t tableBytes = tableElements * sizeof(double) +
        tableRows * sizeof(SpatialCases::SpatialCasesData_t::value_type) +
        static_cast<size_t>(_total_cases + 1) * sizeof(SpatialCases) +
        (_case_windows.empty() ? 0 : static_cast<size_t>(*_case_windows.rbegin() + 1) * sizeof(unsigned int));
    std::string tableTemp;
    buffer << "Dense table alternative: "
        << tableRows << " rows, "
        << tableElements << " doubles, "
        << printString(tableTemp, "%g", static_cast<double>(tableBytes) / 1000000.0) << " MB, "
        << (tableElements ? static_cast<double>(statistics.entries) / static_cast<double>(tableElements) : 0.0) << " fill, "
        << (tableBytes ? static_cast<double>(statistics.estimatedMemoryBytes) / static_cast<double>(tableBytes) : 0.0) << " ratio" << std::endl;

    // Accumulated in bytes, and in size_t: the probability arrays reach 2^32 doubles at a 34 GB
    // table, which is inside the range of tables this line exists to size up, and a 32-bit count
    // of elements would wrap there and report a small number for a table that does not fit.
    // Per-allocation heap headers are not included, so this runs a fraction of a percent low.
    //
    // The walk has to visit every stored row to total the bytes, so the shape of the table
    // comes for free alongside its size:
    //   rows     populated (S, T) pairs, and equally the allocation count, since every row is
    //            its own new double[]. This is how many separate heap blocks a scan jumps
    //            between, which is what makes a large table costly to read at random: the
    //            bytes alone do not say that, and it is the reason a table that fits in RAM
    //            can still run slower than recomputing on demand.
    //   elements doubles actually stored, after addNegativeProbabilitiesFor() trims the
    //            PROBABILITY_UNSET values off both ends of each row.
    //   maxSpan  the longest single row, so the largest contiguous allocation asked of the
    //            allocator, and the worst case for the x range one (S, T) pair can need.
    size_t rows = 0, elements = 0, maxSpan = 0;
    size_t memoryCost = _spatial_cases.size() * sizeof(SpatialCases) +
        _T_index.size() * sizeof(unsigned int); // the T -> row index translation array
    for (const auto& sc : _spatial_cases) {
        rows += sc.getProbabilitiesOfXAtT().size();
        memoryCost += sc.getProbabilitiesOfXAtT().size() * sizeof(SpatialCases::SpatialCasesData_t::value_type);
        for (const auto& prob : sc.getProbabilitiesOfXAtT()) {
            size_t span = prob.second.size();
            elements += span;
            if (span > maxSpan) maxSpan = span;
            memoryCost += span * sizeof(double);
        }
    }
    // Share of the total that is probabilities rather than the pair and vector structure holding
    // them. A low figure means the table is made of many short rows, where the fixed cost per row
    // starts to rival the data in it.
    double payload = memoryCost ?
        static_cast<double>(elements * sizeof(double)) / static_cast<double>(memoryCost) : 0.0;
    // Against a dense bound: what these same rows would cost if each held the whole 0..C range
    // of x. This is a loose comparison, and most of the gap is not a saving anyone engineered:
    // for any (S, T) at most min(S, T) + 1 values of x lie in the distribution at all, usually
    // far fewer than C + 1, so a narrow support accounts for the bulk of it. What the scan rate
    // saves by filling only one side of that support is visible in mean span against max span,
    // not here. Read this as the gain over a naive rectangular array and nothing more.
    double denseBound = static_cast<double>(rows) * static_cast<double>(_total_cases + 1);
    // The scan rate explains the mean span: a one-sided tail stores roughly from the mode to one
    // end, where high-or-low fills both directions and so stores close to twice as much per row.
    const char * scanrate = _scanrate == HIGH ? "high" : (_scanrate == LOW ? "low" : "high-or-low");
    std::string temp;
    buffer << "Lookup cost: " << printString(temp, "%g", static_cast<double>(memoryCost) / 1000000.0) << " MB, "
        << rows << " rows, "
        << elements << " doubles stored, "
        << (rows ? static_cast<double>(elements) / static_cast<double>(rows) : 0.0) << " mean span, "
        << maxSpan << " max span, "
        << payload << " payload, "
        << (denseBound > 0.0 ? static_cast<double>(elements) / denseBound : 0.0) << " of C+1 bound, "
        << scanrate << " rate" << std::endl;

    return buffer.str();
}
