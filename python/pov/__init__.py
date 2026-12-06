"""CloudCaisson proof-of-value benchmark: one command from source tree to executive report.

``make pov-benchmark`` (or ``python -m pov all``) configures and builds the release preset,
runs four suites against real CloudCaisson components and writes two artifacts:

* ``docs/benchmarks/pov-results.json`` - every raw measurement, the environment, the exact
  configuration (profile, seeds), a fingerprint of the source tree and of every binary run;
* ``docs/BENCHMARKS.md`` - the executive report rendered from that JSON alone. Rendering is a
  pure function of the results file, so the same JSON always gives a byte-identical report
  (``python -m pov report`` re-renders it anywhere).

Suites:

* scaling   - single-node vs 3- and 5-node Raft clusters over CloudCaisson-RPC loopback, durable
              WAL, closed-loop clients (bench/pov_bench.cpp --suite scaling);
* recovery  - leader-kill failover trials under load: election time, write RTO, rejoin time,
              RPO (acknowledged writes lost) and duplicate applies (--suite failover); SWIM
              scheduler failover RTO (--suite swim); deterministic bb-chaos simulator sweeps
              across every fault profile, judged by the C++ and the independent Python
              checkers, with replay determinism (python/chaos);
* streaming - bb-runtime inference: naive loader vs streamed vs resident weights, I/O overlap,
              memory, and identical greedy output (bench/runtime_inference_bench.cpp).
"""

SCHEMA = "blackbox-pov/1"
