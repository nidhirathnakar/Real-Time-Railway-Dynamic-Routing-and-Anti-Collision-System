#include <cassert>
#include <numeric>
#include <vector>

#include "RailwayGraph.h"
#include "RouteEngine.h"

int main() {
    RailwayGraph graph;
    for (const auto& node : {"A", "B", "C", "F"}) {
        graph.addNode(node);
    }
    graph.addTrack("A", "B", 10000);
    graph.addTrack("B", "C", 10000);
    graph.addTrack("C", "F", 10000);

    RouteEngine engine(graph);
    const auto route = engine.calculate("A", "F");
    assert(route && route->distance == 30000.0);
    assert(!engine.calculate("X", "F"));
    assert(!engine.calculate("A", "F", {"B"}));
    assert(!engine.calculate("A", "F", {}, {"A->B"}));

    RailwayGraph parallelTrackGraph;
    parallelTrackGraph.addTrack("A", "B", 10000);
    parallelTrackGraph.addTrack("A", "B", 1000);
    parallelTrackGraph.addTrack("B", "F", 2000);

    RouteEngine parallelTrackEngine(parallelTrackGraph);
    const auto parallelTrackRoute =
        parallelTrackEngine.calculate("A", "F");
    assert(parallelTrackRoute);
    assert((parallelTrackRoute->nodes ==
            std::vector<std::string>{"A", "B", "F"}));
    assert((parallelTrackRoute->edgeDistances ==
            std::vector<double>{1000, 2000}));
    assert(parallelTrackRoute->distance == 3000.0);
    assert(std::accumulate(
               parallelTrackRoute->edgeDistances.begin(),
               parallelTrackRoute->edgeDistances.end(),
               0.0) == parallelTrackRoute->distance);
}
