#include "SimulationEngine.h"

#include <algorithm>
#include <chrono>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include "BlockManager.h"
#include "BrakingModel.h"
#include "CollisionDetector.h"
#include "InterlockingController.h"
#include "Logger.h"
#include "Metrics.h"
#include "RailwayGraph.h"
#include "ReservationManager.h"
#include "RouteEngine.h"
#include "Scenario.h"
#include "Switch.h"
#include "TelemetryQueue.h"
#include "Train.h"

namespace {

std::string routeText(const Route& route) {
    std::ostringstream output;

    for (std::size_t index = 0; index < route.nodes.size(); ++index) {
        if (index > 0) {
            output << " -> ";
        }

        output << route.nodes[index];
    }

    return output.str();
}

std::vector<std::string> routeBlocks(const Route& route) {
    std::vector<std::string> result;

    for (std::size_t index = 1; index < route.nodes.size(); ++index) {
        result.push_back(
            route.nodes[index - 1] + "->" + route.nodes[index]
        );
    }

    return result;
}

bool routeContainsBlock(
    const std::vector<std::string>& nodes,
    const std::string& block
) {
    for (std::size_t index = 1; index < nodes.size(); ++index) {
        if (nodes[index - 1] + "->" + nodes[index] == block) {
            return true;
        }
    }

    return false;
}

std::unordered_set<std::string> unavailableEdgesForTrain(
    const ScenarioConfig& scenario,
    const ReservationManager& reservations,
    int trainId,
    const std::string& additionalBlockedEdge = {}
) {
    std::unordered_set<std::string> unavailableEdges(
        scenario.blockedBlocks.begin(),
        scenario.blockedBlocks.end()
    );

    for (const auto& [block, owner] : reservations.snapshot()) {
        if (owner != trainId) {
            unavailableEdges.insert(block);
        }
    }

    if (!additionalBlockedEdge.empty()) {
        unavailableEdges.insert(additionalBlockedEdge);
    }

    return unavailableEdges;
}

} // namespace

int SimulationEngine::run(
    std::chrono::milliseconds step,
    int ticks
) {
    return run(defaultScenario(), step, ticks);
}

int SimulationEngine::run(
    const ScenarioConfig& scenario,
    std::chrono::milliseconds step,
    int ticks
) {
    if (step.count() <= 0 || ticks <= 0) {
        throw std::invalid_argument(
            "Simulation step and ticks must be positive"
        );
    }

    const auto started = std::chrono::steady_clock::now();

    Logger logger;
    Metrics metrics;
    RailwayGraph graph;

    // ---------------------------------------------------------
    // 1. Build the railway graph
    // ---------------------------------------------------------

    for (const auto& node : scenario.nodes) {
        graph.addNode(node);
    }

    for (const auto& track : scenario.tracks) {
        graph.addTrack(
            track.from,
            track.to,
            track.distance
        );
    }

    graph.displayGraph();

    RouteEngine routes(graph);
    BlockManager blocks;

    // ---------------------------------------------------------
    // 2. Create track blocks
    // ---------------------------------------------------------

    for (const auto& track : scenario.tracks) {
        blocks.addBlock(
            TrackBlock(
                track.from + "->" + track.to,
                track.from,
                track.to,
                track.distance,
                30.0
            )
        );
    }

    for (const auto& blockedBlock : scenario.blockedBlocks) {
        blocks.setBlocked(blockedBlock, true);
    }

    ReservationManager reservations;

    InterlockingController interlocking(
        blocks,
        reservations
    );

    // ---------------------------------------------------------
    // 3. Initialize the railway switch, if configured
    // ---------------------------------------------------------

    std::unique_ptr<Switch> junction;

    if (!scenario.switches.empty()) {
        const auto& switchConfig = scenario.switches.front();

        junction = std::make_unique<Switch>(
            switchConfig.id,
            switchConfig.incoming,
            std::unordered_set<std::string>(
                switchConfig.outgoing.begin(),
                switchConfig.outgoing.end()
            )
        );
    }

    CollisionDetector detector;

    if (scenario.trains.empty()) {
        throw std::runtime_error(
            "Scenario must contain at least one train"
        );
    }

    if (!scenario.runtimeObstructionBlock.empty()) {
        if (scenario.runtimeObstructionTriggerTick < 0) {
            throw std::invalid_argument(
                "Runtime obstruction trigger tick must be non-negative"
            );
        }

        const bool obstructionTrackExists = std::any_of(
            scenario.tracks.begin(),
            scenario.tracks.end(),
            [&](const ScenarioTrack& track) {
                return track.from + "->" + track.to ==
                    scenario.runtimeObstructionBlock;
            }
        );
        if (!obstructionTrackExists) {
            throw std::invalid_argument(
                "Runtime obstruction references an unknown track: " +
                scenario.runtimeObstructionBlock
            );
        }

        for (const int affectedTrainId :
             scenario.runtimeObstructionAffectedTrainIds) {
            const bool trainExists = std::any_of(
                scenario.trains.begin(),
                scenario.trains.end(),
                [affectedTrainId](const ScenarioTrain& train) {
                    return train.id == affectedTrainId;
                }
            );
            if (!trainExists) {
                throw std::invalid_argument(
                    "Runtime obstruction references an unknown affected train"
                );
            }
        }
    }

    // ---------------------------------------------------------
    // 4. Create trains and calculate their initial routes
    // ---------------------------------------------------------

    std::vector<std::unique_ptr<Train>> trains;
    std::vector<Route> routesForTrains;
    std::unordered_set<int> trainIds;
    const std::unordered_set<std::string> staticBlockedEdges(
        scenario.blockedBlocks.begin(),
        scenario.blockedBlocks.end()
    );

    for (const auto& config : scenario.trains) {
        if (!trainIds.insert(config.id).second) {
            throw std::invalid_argument(
                "Train IDs must be unique within a scenario"
            );
        }

        auto train = std::make_unique<Train>(
            config.id,
            config.start,
            config.destination,
            config.velocity
        );

        const auto route = routes.calculate(
            config.start,
            config.destination,
            {},
            staticBlockedEdges
        );

        if (!route) {
            throw std::runtime_error(
                "Scenario route calculation failed"
            );
        }

        train->setRoute(*route);

        routesForTrains.push_back(*route);
        trains.push_back(std::move(train));
    }

    // ---------------------------------------------------------
    // 5. Reserve routes in deterministic scenario order
    // ---------------------------------------------------------

    std::vector<bool> routeAuthorized(trains.size(), false);

    for (std::size_t index = 0; index < trains.size(); ++index) {
        const int trainId = trains[index]->getId();
        if (interlocking.authorize(
                trainId,
                routeBlocks(routesForTrains[index]))) {
            routeAuthorized[index] = true;
            metrics.recordSuccessfulReservation();
            continue;
        }

        metrics.recordFailedReservation();
        metrics.recordBlockedRouteAttempt();

        const auto unavailableEdges = unavailableEdgesForTrain(
            scenario,
            reservations,
            trainId
        );
        const auto alternateRoute = routes.calculate(
            trains[index]->getCurrentNode(),
            trains[index]->getDestination(),
            {},
            unavailableEdges
        );

        if (alternateRoute &&
            interlocking.authorize(
                trainId,
                routeBlocks(*alternateRoute))) {
            trains[index]->replaceRemainingRoute(*alternateRoute);
            routesForTrains[index] = *alternateRoute;
            routeAuthorized[index] = true;
            metrics.recordSuccessfulReservation();
        } else {
            metrics.recordFailedReservation();
        }
    }

    const auto firstRoute = routesForTrains.front();

    metrics.setTotalTrains(
        static_cast<int>(trains.size())
    );

    // ---------------------------------------------------------
    // 7. Display route calculation
    // ---------------------------------------------------------

    std::cout
        << "\n========================================\n"
        << "ROUTE CALCULATION\n"
        << "========================================\n"
        << "Train " << trains.front()->getId()
        << "\nStart       : "
        << scenario.trains.front().start
        << "\nDestination : "
        << trains.front()->getDestination()
        << "\nRoute       : "
        << routeText(firstRoute)
        << "\nDistance    : "
        << firstRoute.distance / 1000.0
        << " km\n"
        << "========================================\n";

    logger.route(
        "Train " +
        std::to_string(trains.front()->getId()) +
        ": " +
        routeText(firstRoute)
    );

    for (std::size_t index = 1; index < trains.size(); ++index) {
        logger.route(
            "Train " +
            std::to_string(trains[index]->getId()) +
            " route: " +
            routeText(routesForTrains[index])
        );
    }

    if (junction) {
        logger.info(
            "Switch " +
            scenario.switches.front().id +
            " locked on " +
            junction->getPosition()
        );
    }

    // ---------------------------------------------------------
    // 8. Set up the telemetry queue and consumer
    // ---------------------------------------------------------

    TelemetryQueue queue(128);

    std::vector<Telemetry> latest;

    // Only the consumer thread modifies these completion IDs.
    // They are read after consumer.join(), so there is no
    // concurrent access to the set.
    std::unordered_set<int> completedTrainIds;

    std::jthread consumer([&](std::stop_token) {
        std::map<int, Telemetry> current;

        std::map<int, std::string> lastPrintedBlock;

        std::unordered_set<std::string> reportedEvents;

        std::map<int, std::string> previousBlocks;

        while (const auto event = queue.pop()) {
            const auto latency =
                std::chrono::duration_cast<
                    std::chrono::microseconds
                >(
                    std::chrono::steady_clock::now() -
                    event->timestamp
                );

            metrics.telemetryLatency(latency);

            // Release the previous block when the train changes blocks.
            const auto previous =
                previousBlocks.find(event->id);

            if (previous != previousBlocks.end() &&
                previous->second != event->block &&
                !previous->second.empty()) {

                blocks.releaseOccupancy(
                    previous->second,
                    event->id
                );
            }

            // Record occupancy of the current block.
            if (!event->block.empty()) {
                blocks.occupyBlock(
                    event->block,
                    event->id
                );

                previousBlocks[event->id] = event->block;

            } else {
                previousBlocks.erase(event->id);
            }

            current[event->id] = *event;

            // Remember completed trains. The metrics are updated
            // after the queue has been drained and the thread joined.
            if (event->completed) {
                completedTrainIds.insert(event->id);
            }

            // Build the latest telemetry snapshot for collision detection.
            latest.clear();

            for (const auto& [unused, sample] : current) {
                latest.push_back(sample);
            }

            // -------------------------------------------------
            // Collision and near-miss detection
            // -------------------------------------------------

            for (const auto& collision : detector.inspect(latest)) {
                const auto eventKey =
                    std::to_string(collision.firstTrain) +
                    ":" +
                    std::to_string(collision.secondTrain);

                if (reportedEvents.insert(eventKey).second) {
                    if (collision.type == SafetyEvent::COLLISION) {
                        metrics.recordCollision();

                        logger.safety(
                            "Collision detected"
                        );

                    } else {
                        metrics.recordNearMiss();

                        logger.safety(
                            "Near miss detected"
                        );
                    }
                }
            }

            // -------------------------------------------------
            // Emergency braking metrics
            // -------------------------------------------------

            if (event->brakingStarted) {
                metrics.recordEmergencyBrake();

                logger.safety(
                    "Train " +
                    std::to_string(event->id) +
                    " braking"
                );
            }

            // -------------------------------------------------
            // Display meaningful telemetry updates
            // -------------------------------------------------

            if (lastPrintedBlock[event->id] != event->block ||
                event->brakingStarted ||
                event->completed) {

                std::cout
                    << "Telemetry train "
                    << event->id
                    << " block="
                    << (
                        event->block.empty()
                            ? "yard"
                            : event->block
                    )
                    << " position="
                    << std::fixed
                    << std::setprecision(1)
                    << event->position
                    << " m velocity="
                    << event->velocity
                    << " m/s\n";

                lastPrintedBlock[event->id] = event->block;
            }
        }
    });

    // ---------------------------------------------------------
    // 9. Initialize simulation state
    // ---------------------------------------------------------

    std::vector<bool> trainActive(
        trains.size(),
        true
    );
    std::vector<bool> needsReroute(trains.size(), false);
    std::vector<bool> reroutedForObstruction(trains.size(), false);
    bool runtimeObstructionApplied =
        scenario.runtimeObstructionBlock.empty();

    int executedTicks = 0;

    // IMPORTANT:
    // Never silently increase the caller's tick limit.
    // This preserves engine.run(step, ticks) semantics and
    // ensures engine.run(1ms, 1) executes at most one tick.

    for (; executedTicks < ticks &&
           std::any_of(
               trainActive.begin(),
               trainActive.end(),
               [](bool active) {
                   return active;
               }
           );
         ++executedTicks) {

        if (!runtimeObstructionApplied &&
            executedTicks >= scenario.runtimeObstructionTriggerTick) {
            blocks.setBlocked(scenario.runtimeObstructionBlock, true);
            runtimeObstructionApplied = true;

            logger.warning(
                "Runtime obstruction: block " +
                scenario.runtimeObstructionBlock +
                " is BLOCKED"
            );

            for (std::size_t index = 0; index < trains.size(); ++index) {
                const int trainId = trains[index]->getId();
                if (std::find(
                        scenario.runtimeObstructionAffectedTrainIds.begin(),
                        scenario.runtimeObstructionAffectedTrainIds.end(),
                        trainId
                    ) != scenario.runtimeObstructionAffectedTrainIds.end() &&
                    routeContainsBlock(
                        trains[index]->getRemainingRoute(),
                        scenario.runtimeObstructionBlock
                    )) {
                    needsReroute[index] = true;
                    trains[index]->invalidateMovementAuthority(
                        scenario.runtimeObstructionBlock
                    );
                }
            }
        }

        for (std::size_t index = 0; index < trains.size(); ++index) {
            if (!trainActive[index]) {
                continue;
            }

            const int trainId = trains[index]->getId();

            if (needsReroute[index]) {
                const auto unavailableEdges = unavailableEdgesForTrain(
                    scenario,
                    reservations,
                    trainId,
                    scenario.runtimeObstructionBlock
                );

                const auto remainingRoute =
                    trains[index]->getRemainingRoute();
                const double positionOnEdge =
                    trains[index]->getPositionOnEdge();
                std::optional<Route> candidate;

                if (positionOnEdge > 0.0 &&
                    remainingRoute.size() > 1) {
                    const auto currentBlock =
                        remainingRoute[0] + "->" + remainingRoute[1];
                    const auto routeIndex =
                        trains[index]->getRouteIndex();

                    if (currentBlock !=
                            scenario.runtimeObstructionBlock &&
                        routeIndex <
                            routesForTrains[index].edgeDistances.size()) {
                        const auto tail = routes.calculate(
                            remainingRoute[1],
                            trains[index]->getDestination(),
                            {},
                            unavailableEdges
                        );

                        if (tail) {
                            Route continuousRoute;
                            continuousRoute.nodes.push_back(
                                remainingRoute[0]
                            );
                            continuousRoute.nodes.insert(
                                continuousRoute.nodes.end(),
                                tail->nodes.begin(),
                                tail->nodes.end()
                            );
                            continuousRoute.edgeDistances.push_back(
                                routesForTrains[index]
                                    .edgeDistances[routeIndex]
                            );
                            continuousRoute.edgeDistances.insert(
                                continuousRoute.edgeDistances.end(),
                                tail->edgeDistances.begin(),
                                tail->edgeDistances.end()
                            );
                            continuousRoute.distance =
                                continuousRoute.edgeDistances.front() +
                                tail->distance;
                            candidate = std::move(continuousRoute);
                        }
                    }
                } else {
                    candidate = routes.calculate(
                        trains[index]->getCurrentNode(),
                        trains[index]->getDestination(),
                        {},
                        unavailableEdges
                    );
                }

                if (candidate &&
                    interlocking.authorizeReplacementRoute(
                        trainId,
                        *candidate,
                        trains[index]->getCurrentNode(),
                        trains[index]->getDestination())) {
                    std::vector<std::string> obsolete;
                    const auto candidateBlocks =
                        routeBlocks(*candidate);
                    const std::unordered_set<std::string>
                        replacementBlocks(
                            candidateBlocks.begin(),
                            candidateBlocks.end()
                        );
                    const auto currentBlock =
                        trains[index]->getCurrentBlock();
                    const bool occupyingCurrentBlock =
                        positionOnEdge > 0.0;

                    for (std::size_t routeIndex = 1;
                         routeIndex < remainingRoute.size();
                         ++routeIndex) {
                        const std::string block =
                            remainingRoute[routeIndex - 1] +
                            "->" +
                            remainingRoute[routeIndex];
                        const bool retainCurrentBlock =
                            occupyingCurrentBlock &&
                            block == currentBlock;

                        if (!retainCurrentBlock &&
                            !replacementBlocks.contains(block)) {
                            obsolete.push_back(block);
                        }
                    }

                    interlocking.releaseBlocks(trainId, obsolete);
                    trains[index]->replaceRemainingRoute(*candidate);
                    routesForTrains[index] = *candidate;
                    routeAuthorized[index] = true;
                    needsReroute[index] = false;
                    reroutedForObstruction[index] = true;

                    metrics.recordRouteChange();
                    metrics.recordInterlockingConflictPrevented();
                    logger.route(
                        "Train " +
                        std::to_string(trainId) +
                        " runtime route change: " +
                        routeText(*candidate)
                    );
                }
            }

            if (needsReroute[index]) {
                continue;
            }

            if (!routeAuthorized[index]) {
                const auto unavailableEdges = unavailableEdgesForTrain(
                    scenario,
                    reservations,
                    trainId
                );
                const auto alternative = routes.calculate(
                    trains[index]->getCurrentNode(),
                    trains[index]->getDestination(),
                    {},
                    unavailableEdges
                );

                if (!alternative ||
                    !interlocking.authorize(
                        trainId,
                        routeBlocks(*alternative))) {
                    trains[index]->invalidateMovementAuthority(
                        trains[index]->getCurrentBlock()
                    );
                    continue;
                }

                trains[index]->replaceRemainingRoute(*alternative);
                routesForTrains[index] = *alternative;
                routeAuthorized[index] = true;
                metrics.recordSuccessfulReservation();
            }

            if (!trains[index]->isNextBlockAvailable(blocks)) {
                trains[index]->invalidateMovementAuthority(
                    trains[index]->getCurrentBlock()
                );
                continue;
            }

            const auto event = trains[index]->update(
                step.count() / 1000.0,
                reroutedForObstruction[index] ? 30.0 : 100.0
            );
            queue.push(event);

            if (event.completed) {
                trainActive[index] = false;
                interlocking.release(
                    trainId,
                    routeBlocks(routesForTrains[index])
                );

                logger.info(
                    "Train " +
                    std::to_string(trainId) +
                    " released its completed route"
                );
            }
        }

        metrics.tick();
    }

    // ---------------------------------------------------------
    // Drain telemetry before reading completion results
    // ---------------------------------------------------------

    queue.close();

    consumer.join();

    // Each completed train is recorded once, using its actual
    // completion telemetry event.
    for (const int trainId : completedTrainIds) {
        metrics.recordTrainCompleted();

        logger.info(
            "Train " +
            std::to_string(trainId) +
            " completed its journey"
        );
    }

    // Release any reservations still held by incomplete trains.
    int completedCount = 0;

    for (std::size_t index = 0; index < trains.size(); ++index) {
        if (!trainActive[index]) {
            ++completedCount;
        }

        interlocking.release(
            trains[index]->getId(),
            routeBlocks(routesForTrains[index])
        );
    }

    // ---------------------------------------------------------
    // 17. Print final metrics and safety status
    // ---------------------------------------------------------

    metrics.print(
        std::chrono::duration_cast<
            std::chrono::milliseconds
        >(
            std::chrono::steady_clock::now() - started
        )
    );

    const bool allCompleted =
        completedCount == static_cast<int>(trains.size());

    std::cout
        << "System Status     : "
        << metrics.systemStatus(allCompleted)
        << '\n';

    return executedTicks;
}