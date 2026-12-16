//******************************************************************************
#ifndef __SPACETIMEANALYSIS_H
#define __SPACETIMEANALYSIS_H
//******************************************************************************
#include "Analysis.h"
#include "SpaceTimeCluster.h"
#include "PurelyTemporalCluster.h"
#include "MeasureList.h"
#include "IntermediateClustersContainer.h"

/** forward class declarations */
class SpaceTimeData;

/** Derives from base class to re-define methods for a space-time analysis. */
class CSpaceTimeAnalysis : public CAnalysis {
    protected:
        std::shared_ptr<CSpaceTimeCluster> _cluster_compare; // cluster object utilized to find top cluster
        std::shared_ptr<AbstractTemporalClusterData> _cluster_data;
        std::shared_ptr<CMeasureList> _measure_list; // measure list object utilized in calculated simulation ratio
        std::shared_ptr<CTimeIntervals> _time_intervals; // iterates through temporal windows of cluster data
        CClusterSetCollections _top_clusters; // collection of clusters representing top cluster for each shape

        virtual void                        AllocateSimulationObjects(const AbstractDataSetGateway& DataGateway);
        virtual void                        AllocateTopClustersObjects(const AbstractDataSetGateway& DataGateway);
        virtual const SharedClusterVector_t CalculateTopClusters(tract_t tCenter, const AbstractDataSetGateway & DataGateway);
        virtual double                      MonteCarlo(const DataSetInterface& Interface);
        virtual double                      MonteCarlo(tract_t tCenter, const AbstractDataSetGateway & DataGateway);

    public:
        CSpaceTimeAnalysis(const CParameters& Parameters, const CSaTScanData& DataHub, BasePrint& PrintDirection);
        virtual ~CSpaceTimeAnalysis() {}

        void WriteActionableCoreForWinner(
            const CSpaceTimeCluster& winner,
            const AbstractDataSetGateway& observedGateway,
            std::ostream& profileCSV,
            std::ostream& coreIDsCSV
        ) const;

        /** Three-region temporal concentration core. Partitions the winner's ordered locations into an inner
            core (1..a), a separating middle ring (a+1..b) and an outer ring (b+1..k0), choosing (a,b) to
            maximize a grouped-Bernoulli likelihood subject to p1 > p2 and p3 > p2. The inner core is the
            proposed intervention target. Independent of WriteActionableCoreForWinner - neither calls the other.
            minimumInnerCases guards the inner region against being chosen on a handful of cases; reportTop
            controls how many of the best partitions are written, so the sharpness of the optimum is visible. */
        std::shared_ptr<CCluster> WriteThreeRegionCoreForWinner(
            const CSpaceTimeCluster& winner,
            const AbstractDataSetGateway& observedGateway,
            std::ostream& profileCSV,
            std::ostream& coreIDsCSV,
            const std::vector<double>& simulatedLLRs,
            int minimumInnerCases = 1,
            std::size_t reportTop = 10
        ) const;

        /** Reads the simulated log likelihood ratios this run wrote to <output>.llr.txt and returns
            them sorted descending, so a statistic can be ranked against them by binary search. The
            file is complete by the time the investigation writers run, since the job source that
            owns its writer is destroyed at the end of executeSuccessiveSimulations(). Returns an
            empty vector when the file is absent - the run must have the simulated log likelihood
            ratios ASCII output enabled for it to exist. Note that with iterative scanning the
            writer appends, so the file then holds every analysis pass, not just the current one. */
        static std::vector<double> LoadSimulatedLLRs(const CParameters& parameters);

};
//******************************************************************************
#endif
