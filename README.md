# Real-Time Railway Anti-Collision Simulator

This is a C++20 software simulation and educational project. It is not certified railway safety-critical software and must not be used to control real railway infrastructure.

Its objective is to demonstrate how directed-graph route planning, block reservations, interlocking checks, train movement, obstruction-driven rerouting, braking, telemetry, and safety metrics can fit together in a deterministic simulator.

All internal physical distances are stored in meters. Route and graph output converts meters to kilometers; train velocity, time, and braking use SI units.

The simulator demonstrates a modular railway control workflow:

```text
RAILWAY SIMULATOR
				|
	+-----+------+
	|            |
Infrastructure Trains
	|            |
RailwayGraph  Train
	|            |
Track Blocks  Movement
	|            |
Reservations  Braking Model
	|            |
Interlocking  Movement Authority
	+-----+------+
				|
	 Route Engine
				|
		 Dijkstra
				|
 Dynamic Routing
				|
Collision Detector
				|
	Safety System
				|
	+-----+------+
	|            |
Telemetry  Multithreading
	+-----+------+
				|
		 Metrics
				|
 Final Simulator
```

- `RailwayGraph` and `RouteEngine`: directed weighted infrastructure and Dijkstra routing with blocked-edge alternatives.
- `TrackBlock`, `BlockManager`, `ReservationManager`, and `InterlockingController`: synchronized block state, atomic reservations, and fail-safe movement authorization.
- `Switch`: protected junction position changes. Scenario switch definitions are not currently registered with the simulation's interlocking controller, so they do not constrain runtime routes.
- `Train` and `BrakingModel`: deterministic movement, velocity updates, braking, stopping distance, and arrival state.
- `CollisionDetector`: safe, near-miss, and collision classification for trains sharing a block.
- `TelemetryQueue`: bounded producer-consumer communication using `std::mutex` and `std::condition_variable`.
- `SimulationEngine`: deterministic per-tick scheduling, rerouting, occupancy, safety checks, and telemetry-consumer shutdown.
- `Metrics` and `Logger`: atomic counters, latency measurements, and synchronized operational events.

The simulation demonstrates route reservation, waiting for unavailable blocks, runtime obstruction handling, dynamic rerouting, braking, telemetry processing, and final safety-status reporting. It is an educational model, not a railway control product.

## Build and run

```text
cmake -S . -B build
cmake --build build --parallel 4
ctest --test-dir build --output-on-failure
```

On Windows PowerShell, run the default scenario or select a scenario by name:

```powershell
.\build\railway_simulator.exe
.\build\railway_simulator.exe following
.\build\railway_simulator.exe switch-conflict
.\build\railway_simulator.exe three-train
```

## About

This project is a C++20 educational simulation of railway interlocking, dynamic routing, train movement, block reservation, telemetry, and anti-collision behavior. It models a railway as a directed weighted graph and divides track edges into physical blocks shared by multiple trains.

It demonstrates object-oriented design, STL containers, Dijkstra routing, deterministic simulation ticks, braking physics, synchronized shared state, producer-consumer communication, and event-driven metrics.

This is software simulation only. It is not certified railway safety-critical software and must not be connected to or used for controlling real railway infrastructure.

## Component responsibilities

- `RailwayGraph`: stores directed nodes and weighted track edges.
- `RouteEngine`: calculates shortest routes using Dijkstra and `std::priority_queue`.
- `TrackBlock`: represents a physical track section and its state.
- `BlockManager`: authoritatively tracks reservations and occupancy with `std::shared_mutex`.
- `ReservationManager`: atomically maps block IDs to train owners.
- `InterlockingController`: serializes movement authorization and rejects conflicting routes.
- `Switch`: protects junction positions and refuses changes in a protected area. It is tested as a subsystem, but not currently wired into the scenario scheduler.
- `Train`: updates position, velocity, state, braking, and route progress.
- `BrakingModel`: calculates deterministic SI-unit stopping distance.
- `CollisionDetector`: classifies safe separation, near misses, and collisions.
- `TelemetryQueue`: bounded producer-consumer communication using a queue and condition variables.
- `SimulationEngine`: owns scenario setup, worker lifecycle, occupancy processing, safety checks, and shutdown.
- `Metrics`: records event-driven safety, routing, reservation, completion, and latency values.
- `Logger`: provides synchronized operational and safety output.

## Default scenario

The sample network uses meters internally:

```text
A -> B = 10000 m
A -> D = 15000 m
B -> C = 10000 m
C -> F = 10000 m
D -> E = 10000 m
E -> F = 10000 m
```

The default scenario initially reserves `A -> B -> C -> F` for Train 1. Train 2 cannot reserve that same route and is assigned `A -> D -> E -> F`. At tick 0, the configured runtime obstruction blocks `A->B` and affects Train 1; Train 1 waits for the alternate route's reservations to be released, then reroutes. The `following` scenario uses the same network and obstruction, with Train 2 running at a lower configured speed.

`ScenarioConfig.runtimeObstructionBlock` selects the directed track blocked at runtime. `runtimeObstructionTriggerTick` chooses the simulation tick for the obstruction, and `runtimeObstructionAffectedTrainIds` selects trains to reroute. The default and `following` scenarios configure `A->B` at tick 0 for Train 1; leave the block field empty to disable the runtime obstruction. If an affected train's remaining route uses the blocked track, the route search excludes it.

Available scenarios:

- `default`: two trains; Train 1 is affected by the `A->B` runtime obstruction.
- `following`: two trains at different speeds, retaining the same obstruction and Train 1 reroute behavior.
- `switch-conflict`: statically blocks `A->B`; despite its name, the configured switch position is not currently enforced by `SimulationEngine`.
- `three-train`: three trains share the default network with runtime obstruction disabled. Trains wait for reservations and proceed as earlier trains release their routes.

## Safety and physics flow

```text
Route request
	-> availability check
	-> reservation transaction
	-> interlocking authorization
	-> train movement
	-> occupancy update
	-> braking and collision checks
	-> telemetry and event metrics
```

Stopping distance uses:

```text
reaction distance = velocity * reaction time
braking distance  = velocity^2 / (2 * deceleration)
stopping distance = reaction distance + braking distance
```

An emergency-brake metric is recorded only when a train transitions into braking. Repeated ticks in the same braking state are not counted as new activations.

## Concurrency design

- The simulation thread advances active trains in deterministic scenario order, at most once per tick.
- One RAII-managed `std::jthread` consumes telemetry from the bounded queue; train movement itself is not threaded.
- `std::atomic` protects velocity, brake state, counters, and latency totals.
- `std::mutex` protects train state, queue operations, logging, reservations, and interlocking transactions.
- `std::shared_mutex` protects blocks and switches.
- `std::condition_variable` prevents busy-waiting in the bounded telemetry queue.

The simulation thread publishes telemetry. The consumer updates `BlockManager`, runs `CollisionDetector`, records safety events, and measures telemetry latency. The queue is closed and drained before the consumer is joined and completion metrics are reported.

## Event-driven metrics

Metrics are generated by actual subsystem results:

- A rejected conflicting authorization records a failed reservation and blocked-route attempt.
- A successfully assigned runtime replacement route records a route change and a prevented interlocking conflict.
- A transition into braking records one emergency-brake activation.
- A train reaching its destination records a completion event.

The final status is based on actual completion and detected safety events:

- `SAFE`: every train completed and both collision and near-miss counts are zero.
- `NOT SAFE`: every train completed, but at least one collision or near miss was detected.
- `INCOMPLETE - NOT SAFE`: one or more trains did not complete within the simulation tick limit. This status takes priority if a safety event also occurred.

Emergency braking and prevented interlocking conflicts are protective actions and do not by themselves make the final status unsafe. The `Collisions Prevented` counter is exposed in the metrics output but is not currently incremented by the simulation engine; successful reroutes are counted as prevented interlocking conflicts instead.

The metrics report also includes train/completion totals, route changes, blocked-route attempts, successful and failed reservations, emergency-brake activations, telemetry latency, simulation ticks, and elapsed duration. Counts and latency values depend on the selected scenario and run environment; they are observations, not real-world safety guarantees.

## Source layout

```text
include/    Public class and value-type declarations
src/        Production implementations and main entry point
tests/      Subsystem and integration tests
data/       Reserved for future scenario/configuration files
build/      Generated CMake output
```

## Limitations

This remains an educational console simulation. Scenario configuration is compiled into the program; it is not loaded from a configuration file. Scenario switch definitions are constructed and displayed but are not registered with the simulation's interlocking controller, so switch positions do not constrain runtime routes.

Track-block IDs are formed from directed endpoints (for example, `A->B`). Parallel graph edges with the same endpoints can have different route distances, which the route engine preserves, but they share one reservation/occupancy block in the simulation and cannot be reserved as independently identified physical tracks. If a runtime obstruction is applied while an affected train is already partway across that exact edge, the current scheduler does not construct a mid-edge bypass route; the train waits rather than entering or advancing through the blocked track.

The simulator does not provide certified signaling hardware integration, formal safety assurance, real-world railway operating-rule enforcement, or safety certification. It must not be connected to or used for controlling real railway infrastructure.

The command-line program reports an incomplete run in its printed metrics and safety status, but currently exits with a success code unless an exception occurs. Check `System Status` when running scenarios or automating demonstrations.