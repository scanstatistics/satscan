//******************************************************************************
#include "SaTScan.h"
#pragma hdrstop
//******************************************************************************
#include "SpaceTimeAnalysis.h"
#include "MakeNeighbors.h"
#include "ClusterData.h"
#include "SSException.h"
#include "BatchedLikelihoodCalculation.h"
#include "SpaceTimePermutationDataSetHandler.h"
#include "LoglikelihoodRatioWriter.h"
#include "stsASCIIFileWriter.h"
#include "FileName.h"
#include <fstream>
#include <cstdlib>

/** Constructor */
CSpaceTimeAnalysis::CSpaceTimeAnalysis(const CParameters& Parameters, const CSaTScanData& DataHub, BasePrint& PrintDirection)
:CAnalysis(Parameters, DataHub, PrintDirection), _top_clusters(DataHub) {}


void CSpaceTimeAnalysis::WriteActionableCoreForWinner(
    const CSpaceTimeCluster& winner, const AbstractDataSetGateway& observedGateway,
    std::ostream& profileCSV, std::ostream& coreIDsCSV
) const {
    // Use the observed winner's center and time indices.
    const tract_t center = winner.GetCentroidIndex();
    CSpaceTimeCluster probe(_cluster_data_factory.get(), observedGateway);
    probe.Initialize(center);
    probe.m_nFirstInterval = winner.m_nFirstInterval;
    probe.m_nLastInterval = winner.m_nLastInterval;
    // Single-dataset prototype: total cases C and interval cases T.
    ActionableHG::count_t C = 0, T = 0;
    for (tract_t id = 0; id < _data_hub.m_nGridTracts; ++id) {
        const auto inTime = probe.GetObservedCountForTract(id, _data_hub, 0);
        const auto outTime = probe.GetCountForTractOutside(id, _data_hub, 0);
        T += inTime;
        C += inTime + outTime;
    }
    // Recreate the same circle ordering as the ordinary scan.
    CentroidNeighbors neighbors(0, _data_hub, center);
    tract_t* fullIDs = neighbors.GetRawIntegerArray();
    unsigned short* shortIDs = neighbors.GetRawUnsignedShortArray();
    const tract_t maxK = std::min(neighbors.GetNumNeighbors(), static_cast<tract_t>(winner.getNumIdentifiers()));
    ActionableHG::count_t S = 0, x = 0;
    ActionableHG::CoreChoice best;
    //profileCSV << "k,C,S,T,x,HG_LLR,F,HG_times_F\n";
    for (tract_t k = 0; k < maxK; ++k) {
        const tract_t id = shortIDs ? tract_t(shortIDs[k]) : fullIDs[k];
        const auto inTime = probe.GetObservedCountForTract(id, _data_hub, 0);
        const auto outTime = probe.GetCountForTractOutside(id, _data_hub, 0);
        x += inTime;
        S += inTime + outTime;
        const double llr = ActionableHG::exactHGLLR(C, S, T, x);
        const double f = (1.0 - double(S) / C) * (double(C - T) / (C - 1));
        const double q = llr * f;
        ActionableHG::consider(best, C, S, T, x, static_cast<std::size_t>(k + 1));
        profileCSV << center << "," << (k + 1) << "," << C << "," << S << "," << T
            << "," << x << "," << llr << "," << f << "," << q << std::endl;
    }
    // Actually persist the winner, rather than only printing all prefixes.
    //coreIDsCSV << "selected_neighbors,HG_LLR,HG_times_F,location_ids\n";
    coreIDsCSV << center << "-initial," << winner.getNumIdentifiers() << "," << winner.m_nRatio << "," << "n/a" << ",";
    for (size_t j = 0; j < winner.getNumIdentifiers(); ++j) {
        if (j) coreIDsCSV << ";";
        coreIDsCSV << (shortIDs ? tract_t(shortIDs[j]) : fullIDs[j]);
    } coreIDsCSV << std::endl;
    coreIDsCSV << center << "-best," << best.neighbors << "," << best.hgLLR << "," << best.score << ",";
    for (std::size_t j = 0; j < best.neighbors; ++j) {
        if (j) coreIDsCSV << ";";
        coreIDsCSV << (shortIDs ? tract_t(shortIDs[j]) : fullIDs[j]);
    } coreIDsCSV << std::endl;
}


namespace { // Three-region temporal concentration core.

    /** Number of simulated LLRs at or above 'value', for a vector sorted descending. Uses the same
        tolerance as SimulationVariables::add_llr so exact ties are counted the same way the scan
        counts them. */
    std::size_t countAtOrAbove(const std::vector<double>& sortedDesc, double value) {
        const double threshold = value - DBL_CMP_TOLERANCE;
        const auto itr = std::upper_bound(sortedDesc.begin(), sortedDesc.end(), threshold,
                                          [](double a, double b) { return a > b; });
        return static_cast<std::size_t>(std::distance(sortedDesc.begin(), itr));
    }

    /** Recurrence interval (years, days) for a Monte Carlo p-value. Mirrors the Monte Carlo branch
        of CCluster::GetRecurrenceInterval; the Gumbel branch is deliberately not reproduced, so a
        run reporting Gumbel p-values will not match the result file here. Keep in sync with that
        function. Returns false when the analysis is not prospective, where no interval is defined. */
    bool recurrenceIntervalFor(const CParameters& parameters, const CSaTScanData& dataHub,
                               double pValue, double& years, double& days) {
        if (!parameters.GetIsProspectiveAnalysis() || pValue <= 0.0) return false;
        const double intervals = static_cast<double>(
            dataHub.GetNumTimeIntervals() - dataHub.GetProspectiveStartIndex() + 1);
        const double adjustedP = 1.0 - std::pow(1.0 - pValue, 1.0 / intervals);
        if (adjustedP <= 0.0) return false;
        if (parameters.GetTimeAggregationUnitsType() == GENERIC) {
            const double units = static_cast<double>(parameters.GetTimeAggregationLength()) / adjustedP;
            years = std::max(units, 1.0); days = std::max(units, 1.0);
            return true;
        }
        ProspectiveFrequency frequencyType = parameters.getProspectiveFrequencyType();
        double units = 0.0;
        switch (parameters.getProspectiveFrequencySelection()) {
            case SAMEAS_TIMEAGG:
                units = static_cast<double>(parameters.GetTimeAggregationLength()) / adjustedP;
                switch (parameters.GetTimeAggregationUnitsType()) {
                    case YEAR: frequencyType = YEARLY; break;
                    case MONTH: frequencyType = MONTHLY; break;
                    case DAY: frequencyType = DAILY; break;
                    default: return false;
                } break;
            case EVERY_X:
                units = static_cast<double>(parameters.getProspectiveFrequency()) / adjustedP; break;
            case X_TIMES_PER:
                units = (1.0 / static_cast<double>(parameters.getProspectiveFrequency())) / adjustedP; break;
            default: return false;
        }
        switch (frequencyType) {
            case YEARLY:    years = units;        days = std::max(units * AVERAGE_DAYS_IN_YEAR, 1.0); return true;
            case QUARTERLY: years = units / 4.0;  days = std::max((units / 4.0) * AVERAGE_DAYS_IN_YEAR, 1.0); return true;
            case MONTHLY:   years = units / 12.0; days = std::max((units / 12.0) * AVERAGE_DAYS_IN_YEAR, 1.0); return true;
            case WEEKLY:    years = units / 52.0; days = std::max((units / 52.0) * AVERAGE_DAYS_IN_YEAR, 1.0); return true;
            case DAILY:     years = units / AVERAGE_DAYS_IN_YEAR; days = std::max(units, 1.0); return true;
            default: return false;
        }
    }

    /** Writes "<rank>,<p>,<ri_years>,<ri_days>" for a statistic, or n/a fields when there are no
        simulated LLRs to rank against. p follows CCluster::GetMonteCarloPValue for a completed run:
        rank / (simulations + 1), with rank = 1 + the number of simulated LLRs at or above it. */
    std::size_t writeRankFields(std::ostream& os, const std::vector<double>& sortedDesc, double statistic,
                         const CParameters& parameters, const CSaTScanData& dataHub) {
        if (sortedDesc.empty()) { os << "n/a,n/a,n/a,n/a"; return 1; }
        const std::size_t rank = countAtOrAbove(sortedDesc, statistic) + 1;
        const double p = static_cast<double>(rank) / static_cast<double>(sortedDesc.size() + 1);
        os << rank << "," << p << ",";
        double years = 0.0, days = 0.0;
        if (recurrenceIntervalFor(parameters, dataHub, p, years, days)) os << years << "," << days;
        else os << "n/a,n/a";
        return rank;
    }

    /** Grouped-Bernoulli log-likelihood contribution for one region, using 0*log(0) = 0.
        p = x/S is the region's MLE, so this is already the maximized contribution. */
    double regionLogLik(ActionableHG::count_t S, ActionableHG::count_t x) {
        if (S <= 0) return 0.0;
        const double p = static_cast<double>(x) / static_cast<double>(S);
        double ll = 0.0;
        if (x > 0) ll += static_cast<double>(x) * std::log(p);
        if (S - x > 0) ll += static_cast<double>(S - x) * std::log(1.0 - p);
        return ll;
    }

    struct ThreeRegionPartition {
        tract_t a = 0, b = 0;
        ActionableHG::count_t S1 = 0, x1 = 0, S2 = 0, x2 = 0, S3 = 0, x3 = 0;
        measure_t e1 = 0;
        double L = -std::numeric_limits<double>::max();
        double p1() const { return S1 > 0 ? static_cast<double>(x1) / static_cast<double>(S1) : 0.0; }
        double p2() const { return S2 > 0 ? static_cast<double>(x2) / static_cast<double>(S2) : 0.0; }
        double p3() const { return S3 > 0 ? static_cast<double>(x3) / static_cast<double>(S3) : 0.0; }
    };
}

/** Reads <output>.llr.txt into a vector sorted descending - see the declaration. */
std::vector<double> CSpaceTimeAnalysis::LoadSimulatedLLRs(const CParameters& parameters) {
    std::vector<double> values;
    // Build the same path ASCIIDataFileWriter::Setup builds: the result file name with its
    // extension replaced by the writer extension plus the ASCII extension.
    FileName name;
    name.setFullPath(parameters.GetOutputFileName().c_str());
    std::string extension(LoglikelihoodRatioWriter::LOG_LIKELIHOOD_FILE_EXT);
    extension += ASCIIDataFileWriter::ASCII_FILE_EXT;
    name.setExtension(extension.c_str());
    std::string path;
    std::ifstream stream(name.getFullPath(path).c_str());
    if (!stream) return values;
    // One value per line. A leading column-header line is skipped by the parse check, as is any
    // blank line; the writer emits a trailing space after the value, which strtod stops on.
    std::string line;
    while (std::getline(stream, line)) {
        char* end = 0;
        const double value = std::strtod(line.c_str(), &end);
        if (end != line.c_str()) values.push_back(value);
    }
    std::sort(values.begin(), values.end(), [](double a, double b) { return a > b; });
    return values;
}

/** Three-region temporal concentration core - see the declaration for the model.

    Note that the objective depends only on the per-region case counts (Si, xi), so the overall totals C and T
    that WriteActionableCoreForWinner needs do not appear here and are not computed. */
std::shared_ptr<CCluster> CSpaceTimeAnalysis::WriteThreeRegionCoreForWinner(
    const CSpaceTimeCluster& winner, const AbstractDataSetGateway& observedGateway,
    std::ostream& profileCSV, std::ostream& coreIDsCSV, const std::vector<double>& simulatedLLRs,
    int minimumInnerCases, std::size_t reportTop
) const {
    // Cluster to replace current winner.
    // TODO: My current understanding is that we'll selectively call this function - in situations where
    //       we don't want this expansive cluster, and are either going to replace it with a geographically
    //       smaller cluster, or no cluster at all (discarding this winner).
    std::shared_ptr<CCluster> replaceWith;

    // Use the observed winner's center and time indices.
    const tract_t center = winner.GetCentroidIndex();
    CSpaceTimeCluster probe(_cluster_data_factory.get(), observedGateway);
    probe.Initialize(center);
    probe.m_nFirstInterval = winner.m_nFirstInterval;
    probe.m_nLastInterval = winner.m_nLastInterval;
    // Recreate the same circle ordering as the ordinary scan.
    CentroidNeighbors neighbors(0, _data_hub, center);
    tract_t* fullIDs = neighbors.GetRawIntegerArray();
    unsigned short* shortIDs = neighbors.GetRawUnsignedShortArray();
    const tract_t k0 = std::min(neighbors.GetNumNeighbors(), static_cast<tract_t>(winner.getNumIdentifiers()));
    // Prefix sums over the cluster's ordered locations:
    //   S[k] = cases in the first k locations over the entire study period
    //   x[k] = cases in the first k locations during the detected interval
    //   e[k] = expected in the first k locations during the detected interval
    std::vector<ActionableHG::count_t> S(static_cast<std::size_t>(k0) + 1, 0);
    std::vector<ActionableHG::count_t> x(static_cast<std::size_t>(k0) + 1, 0);
    std::vector<measure_t> e(static_cast<std::size_t>(k0) + 1, 0);
    for (tract_t k = 1; k <= k0; ++k) {
        const tract_t id = shortIDs ? tract_t(shortIDs[k - 1]) : fullIDs[k - 1];
        const auto XinTime = probe.GetObservedCountForTract(id, _data_hub, 0);
        const auto EinTime = probe.GetExpectedCountForTract(id, _data_hub, 0, false);
        const auto XoutTime = probe.GetCountForTractOutside(id, _data_hub, 0);
        x[k] = x[k - 1] + XinTime;
        e[k] = e[k - 1] + EinTime;
        S[k] = S[k - 1] + XinTime + XoutTime;
    }
    // Margins for the hypergeometric statistic, taken exactly as the scan itself takes them in
    // HypergeometricTemporalDataEvaluator::CompareClusterSet: C is every case, and T is the cases
    // in the detected interval across the whole region, off the purely-temporal cumulative array.
    const ActionableHG::count_t C = _data_hub.GetTotalCases();
    const count_t* ptCounts = _data_hub.GetDataSetHandler().GetDataSet().getCaseData_PT();
    const ActionableHG::count_t T = ptCounts[winner.m_nFirstInterval] - ptCounts[winner.m_nLastInterval];
    // The whole cluster's statistic, recomputed from these prefix sums. It should reproduce the
    // winner's reported test statistic; if it does not, the circle ordering or the margins are wrong.
    const ActionableHG::count_t S0 = S[static_cast<std::size_t>(k0)];
    const ActionableHG::count_t x0 = x[static_cast<std::size_t>(k0)];
    const double ellCluster = ActionableHG::upperTailScore(C, S0, T, x0);
    // A three-region split needs at least three locations.
    if (k0 < 3) {
        coreIDsCSV << center << "," << k0 << ",0,0,0,n/a,n/a,0," << C << "," << T << ",0,0,n/a,"
            << S0 << "," << x0 << "," << ellCluster << ",n/a," << simulatedLLRs.size() << ",n/a,n/a,n/a,n/a,";
        writeRankFields(coreIDsCSV, simulatedLLRs, ellCluster, _parameters, _data_hub);
        coreIDsCSV << ",too-few-locations" << std::endl;
        return replaceWith;
    }
    // Search 1 <= a < b < k0. O(k0^2) with the prefix sums, run once per reported cluster.
    // Ordered by descending L, ties broken toward the smaller core.
    auto before = [](const ThreeRegionPartition& l, const ThreeRegionPartition& r) {
        if (l.L != r.L) return l.L > r.L;
        return l.a < r.a;
    };
    std::vector<ThreeRegionPartition> top;
    std::uint64_t feasible = 0, rejectedByShape = 0, rejectedByCounts = 0;
    for (tract_t a = 1; a + 1 < k0; ++a) {
        for (tract_t b = a + 1; b < k0; ++b) {
            ThreeRegionPartition c;
            c.a = a; 
            c.b = b;
            c.S1 = S[a]; 
            c.x1 = x[a];
            c.e1 = e[a];
            c.S2 = S[b] - S[a];
            c.x2 = x[b] - x[a];
            c.S3 = S[static_cast<std::size_t>(k0)] - S[b];
            c.x3 = x[static_cast<std::size_t>(k0)] - x[b];
            // Every region needs cases, and the inner core needs enough of them to mean anything.
            if (c.S1 < minimumInnerCases || c.S2 < 1 || c.S3 < 1) { 
                ++rejectedByCounts; continue; 
            }
            // Elevated core, weaker separating ring, renewed outer signal.
            if (!(c.p1() > c.p2() && c.p3() > c.p2())) { 
                ++rejectedByShape; continue; 
            }
            ++feasible;
            c.L = regionLogLik(c.S1, c.x1) + regionLogLik(c.S2, c.x2) + regionLogLik(c.S3, c.x3);
            auto pos = std::upper_bound(top.begin(), top.end(), c, before);
            if (pos != top.end() || top.size() < reportTop) {
                top.insert(pos, c);
                if (top.size() > reportTop) top.pop_back();
            }
        }
    }
    if (top.empty()) {
        coreIDsCSV << center << "," << k0 << ",0,0,0,n/a,n/a,0," << C << "," << T << ",0,0,n/a,"
            << S0 << "," << x0 << "," << ellCluster << ",n/a," << simulatedLLRs.size() << ",n/a,n/a,n/a,n/a,";
        writeRankFields(coreIDsCSV, simulatedLLRs, ellCluster, _parameters, _data_hub);
        coreIDsCSV << ",no-feasible-partition" << std::endl;
        return replaceWith;
    }
    for (std::size_t r = 0; r < top.size(); ++r) {
        const ThreeRegionPartition& c = top[r];
        profileCSV << center << "," << k0 << "," << (r + 1) << "," << c.a << "," << c.b
            << "," << c.S1 << "," << c.x1 << "," << c.e1 << "," << c.p1()
            << "," << c.S2 << "," << c.x2 << "," << c.p2()
            << "," << c.S3 << "," << c.x3 << "," << c.p3()
            << "," << c.L << "," << ActionableHG::upperTailScore(C, c.S1, T, c.x1) << std::endl;
    }
    // The gap to the runner-up says whether the boundary is identified or the objective is flat.
    const ThreeRegionPartition& best = top.front();
    coreIDsCSV << center << ","<< k0 << "," << best.a << "," << best.b << "," << best.L << ",";
    if (top.size() > 1) coreIDsCSV << (best.L - top[1].L); else coreIDsCSV << "n/a";
    // ellDrop is how much test statistic is surrendered by reporting the core instead of the whole
    // cluster - i.e. how large a size penalty would have to be before the core could win.
    const double ellCore = ActionableHG::upperTailScore(C, best.S1, T, best.x1);
    coreIDsCSV << "," << feasible
        << "," << C << "," << T
        << "," << best.S1 << "," << best.x1 << ","<< best.e1 << "," << ellCore
        << "," << S0 << "," << x0 << "," << ellCluster
        << "," << (ellCluster - ellCore)
        << "," << simulatedLLRs.size() << ",";
    // Rank the core, then the whole cluster. The cluster block should reproduce the p-value and
    // recurrence interval in the result file, which is the check that the ranking is being done
    // the same way the scan does it.
    const std::size_t rank = writeRankFields(coreIDsCSV, simulatedLLRs, ellCore, _parameters, _data_hub);
    coreIDsCSV << ",";
    writeRankFields(coreIDsCSV, simulatedLLRs, ellCluster, _parameters, _data_hub);
    coreIDsCSV << ",";
    for (tract_t j = 0; j < best.a; ++j) {
        if (j) coreIDsCSV << ";";
        coreIDsCSV << (shortIDs ? tract_t(shortIDs[j]) : fullIDs[j]);
    }
    coreIDsCSV << std::endl;

    // Use the observed winner's center and time indices.
    replaceWith.reset(new  CSpaceTimeCluster(_cluster_data_factory.get(), observedGateway));
    replaceWith->Initialize(center);
    replaceWith->m_nRatio = ellCore;
    replaceWith->setRankExplicit(rank);
    replaceWith->m_nFirstInterval = winner.m_nFirstInterval;
    replaceWith->m_nLastInterval = winner.m_nLastInterval;
    TemporalData& Data = (TemporalData&)*(replaceWith->GetClusterData());
    Data.gtCases = best.x1;
    Data.gtMeasure = best.e1;
    replaceWith->_num_identifiers = best.S1;
    replaceWith->SetCartesianRadius(_data_hub);
    replaceWith->setMostCentralIdentifier(_data_hub);
    replaceWith->setAsHierarchicalCluster(winner.isHierarchicalCluster());
    return replaceWith;
}



/** Allocates objects used during simulations, instead of repeated allocations
    for each simulation. Which objects that are allocated depends on whether
    the simluations process uses same process as real data or uses measure list. */
void CSpaceTimeAnalysis::AllocateSimulationObjects(const AbstractDataSetGateway& DataGateway) {
    try {
        //create new time intervals object - delete existing object used during real data process
        _time_intervals.reset(GetNewTemporalDataEvaluatorObject(
            _parameters.GetAnalysisType() == PROSPECTIVESPACETIME ? ALLCLUSTERS : _parameters.GetIncludeClustersType(), SUCCESSIVELY
        ));
        // If this is a space-time permutation analysis, using hypergeometric, then we now need to associate
        // the probabilities lookup(s) with the time interval object.
        if (_parameters.getSTPasHypergeometric()) {
            for (auto dataset : _data_hub.GetDataSetHandler().getDataSets())
                _time_intervals->associate(dataset->getHyperProbLkup());
        }
        //create simulation objects based upon which process used to perform simulations
        if (_replica_process_type == MeasureListEvaluation)
            _measure_list.reset(GetNewMeasureListObject());
        _cluster_data.reset(_cluster_data_factory->GetNewSpaceTimeClusterData(DataGateway));
    } catch (prg_exception& x) {
        x.addTrace("AllocateSimulationObjects()","CSpaceTimeAnalysis");
        throw;
    }
}

/** Allocates objects used during calculation of most likely clusters, instead of repeated allocations for each grid point. */
void CSpaceTimeAnalysis::AllocateTopClustersObjects(const AbstractDataSetGateway& DataGateway) {
    try {
        //create new time intervals object - delete existing object used during real data process
        _time_intervals.reset(GetNewTemporalDataEvaluatorObject(
            _parameters.GetAnalysisType() == PROSPECTIVESPACETIME ? ALIVECLUSTERS : _parameters.GetIncludeClustersType(), SUCCESSIVELY
        ));
        // If this is a space-time permutation analysis, using hypergeometric, then we now need to calculate
        // the probabilities lookup(s), then associate with the time interval object.
        if (_parameters.getSTPasHypergeometric()) {
            for (auto dataset: _data_hub.GetDataSetHandler().getDataSets())
                _time_intervals->associate(dataset->getHyperProbLkup());
        }
        //create cluster object used as comparator when iterating over centroids and time intervals
        _cluster_compare.reset(new CSpaceTimeCluster(_cluster_data_factory.get(), DataGateway));
        //initialize list of top circle/ellipse clusters
        _top_clusters.setTopClusters(*_cluster_compare);
    } catch (prg_exception& x) {
        x.addTrace("AllocateTopClustersObjects()","CSpaceTimeAnalysis");
        throw;
    }
}

/** Calculates the top clusters about centroid and returns collection for each spatial expansion stop. */
const SharedClusterVector_t CSpaceTimeAnalysis::CalculateTopClusters(tract_t tCenter, const AbstractDataSetGateway& DataGateway) {
    _top_clusters.resetAboutCentroid(tCenter);
    _time_intervals->setIntervalRange(tCenter);
    //Iterate over circle/ellipse(s) - remember that circle is allows zero'th item.
    for (tract_t k=0; k <= _parameters.GetNumTotalEllipses(); ++k) {
        CentroidNeighbors CentroidDef(k, _data_hub, tCenter);
        _top_clusters.resetNeighborCounts(k);
        _cluster_compare->Initialize(tCenter);
        _cluster_compare->SetEllipseOffset(k, _data_hub);
        _cluster_compare->CalculateTopClusterAboutCentroidDefinition(DataGateway, CentroidDef, _top_clusters.getClusterSet(k), *_time_intervals);
    }
    SharedClusterVector_t clusters;
    return _top_clusters.getTopClusters(clusters);
}

/** Returns loglikelihood ratio for Monte Carlo replication using same algorithm as real data. */
double CSpaceTimeAnalysis::MonteCarlo(tract_t tCenter, const AbstractDataSetGateway& DataGateway) {
    tract_t t, tNumNeighbors, * pIntegerArray;
    unsigned short * pUnsignedShortArray;
    std::vector<double> vMaximizingValues(_parameters.GetNumTotalEllipses() + 1, -std::numeric_limits<double>::max());
    std::vector<double>::iterator itr, itr_end;

    _time_intervals->setIntervalRange(tCenter);
    for (int j=0; j <= _parameters.GetNumTotalEllipses(); ++j) {
        double& dShapeMaxValue = vMaximizingValues[j];
        _cluster_data->InitializeData();
        CentroidNeighbors CentroidDef(j, _data_hub, tCenter);
        tNumNeighbors = CentroidDef.GetNumNeighbors();
        pUnsignedShortArray = CentroidDef.GetRawUnsignedShortArray();
        pIntegerArray = CentroidDef.GetRawIntegerArray();
        for (t=0; t < tNumNeighbors; ++t) {
            _cluster_data->AddNeighborData((pUnsignedShortArray ? (tract_t)pUnsignedShortArray[t] : pIntegerArray[t]), DataGateway);
            dShapeMaxValue = std::max(dShapeMaxValue, _time_intervals->ComputeMaximizingValue(*_cluster_data));
        }
    }
    //if maximizing value is not a ratio/test statistic, convert them now
    if (_data_hub.GetDataSetHandler().GetNumDataSets() == 1 /* && !_parameters.getSTPasHypergeometric()*/)
        for (auto& maxVal: vMaximizingValues)
            maxVal = _likelihood_calculator->CalculateFullStatistic(maxVal);

    //determine which ratio/test statistic is the greatest, be sure to apply compactness correction
    double dPenalty = _data_hub.GetParameters().GetNonCompactnessPenaltyPower();
    double dMaximizingValue = vMaximizingValues.front() * CalculateNonCompactnessPenalty(_data_hub.GetEllipseShape(0), dPenalty);
    for (t=1,itr=vMaximizingValues.begin()+1,itr_end=vMaximizingValues.end(); itr != itr_end; ++itr, ++t) {
        *itr *= CalculateNonCompactnessPenalty(_data_hub.GetEllipseShape(t), dPenalty);
        dMaximizingValue = std::max(*itr, dMaximizingValue);
    }
    return dMaximizingValue;
}

/** Returns log likelihood ratio for Monte Carlo replication. */
double CSpaceTimeAnalysis::MonteCarlo(const DataSetInterface& Interface) {
    SpaceTimeData * pSpaceTimeData=0;
    if ((pSpaceTimeData = dynamic_cast<SpaceTimeData*>(_cluster_data.get())) == 0)
        throw prg_error("Cluster data object could not be dynamically casted to SpaceTimeData type.\n", "MonteCarlo()");
    _measure_list->Reset();
    //Iterate over circle/ellipse(s) - remember that circle is allows zero'th item.
    for (tract_t k=0; k <= _parameters.GetNumTotalEllipses(); ++k) {
        CentroidNeighbors CentroidDef(k, _data_hub);
        for (tract_t i=0; i < _data_hub.m_nGridTracts; ++i) {
            CentroidDef.Set(i);
            _time_intervals->setIntervalRange(i);
            pSpaceTimeData->AddNeighborDataAndCompare(CentroidDef, Interface, *_time_intervals, *_measure_list);
        }
        _measure_list->SetForNextIteration(k);
    }
    return _measure_list->GetMaximumLogLikelihoodRatio();
}
