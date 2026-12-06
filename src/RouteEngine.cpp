#include "RouteEngine.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <queue>

RouteEngine::RouteEngine(const RailwayGraph& railwayGraph) : graph(railwayGraph) {
}

std::optional<Route> RouteEngine::calculate(
    const std::string& start,
    const std::string& destination,
    const std::unordered_set<std::string>& blockedNodes,
    const std::unordered_set<std::string>& blockedEdges
) const {
    if (!graph.hasNode(start) || !graph.hasNode(destination) ||
        blockedNodes.contains(start) || blockedNodes.contains(destination)) {
        return std::nullopt;
    }

    using QueueEntry = std::pair<double, std::string>;
    struct PreviousStep {
        std::string node;
        double edgeDistance;
    };

    std::priority_queue<QueueEntry, std::vector<QueueEntry>, std::greater<>> frontier;
    std::unordered_map<std::string, double> distances;
    std::unordered_map<std::string, PreviousStep> previous;
    distances[start] = 0.0;
    frontier.emplace(0.0, start);

    while (!frontier.empty()) {
        const auto [distance, node] = frontier.top();
        frontier.pop();
        if (distance != distances[node]) {
            continue;
        }
        if (node == destination) {
            break;
        }

        for (const auto& edge : graph.getNeighbors(node)) {
            const std::string edgeKey = node + "->" + edge.destination;
            if (blockedNodes.contains(edge.destination) || blockedEdges.contains(edgeKey)) {
                continue;
            }
            const double candidate = distance + edge.distance;
            if (!distances.contains(edge.destination) || candidate < distances[edge.destination]) {
                distances[edge.destination] = candidate;
                previous[edge.destination] = {node, edge.distance};
                frontier.emplace(candidate, edge.destination);
            }
        }
    }

    if (!distances.contains(destination) || !std::isfinite(distances[destination])) {
        return std::nullopt;
    }

    Route route{{}, {}, 0.0};
    for (std::string node = destination;;) {
        route.nodes.push_back(node);
        if (node == start) {
            break;
        }
        const auto& step = previous.at(node);
        route.edgeDistances.push_back(step.edgeDistance);
        node = step.node;
    }
    std::reverse(route.nodes.begin(), route.nodes.end());
    std::reverse(route.edgeDistances.begin(), route.edgeDistances.end());
    for (const double edgeDistance : route.edgeDistances) {
        route.distance += edgeDistance;
    }
    return route;
}
