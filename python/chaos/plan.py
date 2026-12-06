"""Fault plans: the data a chaos simulation runs (see include/blackbox/chaos/plan.hpp).

A :class:`Plan` serialises to exactly the JSON ``bb-chaos`` parses. Faults are plain dicts
(``{"at": 300, "kind": "partition_leader", ...}``) validated against :data:`FAULT_FIELDS`, so a
plan can be edited, shrunk and diffed as data. :func:`generate` builds a plan from a seed and
a profile with the SplitMix64 stream shared with C++, so ``generate(seed, profile)`` is a
complete, portable name for a scenario.
"""

from __future__ import annotations

import copy
import json
from dataclasses import asdict, dataclass, field
from typing import Any

from .rng import Rng

WORKER = "worker"

FAIL_POINTS = (
    "disk.write",
    "disk.sync",
    "raft.wal.before_write",
    "raft.wal.before_sync",
    "raft.wal.after_sync",
    "raft.wal.rewrite.before_rename",
    "raft.host.before_send",
    "raft.host.before_apply",
    "saga.log.before_write",
    "saga.log.before_sync",
    "saga.log.after_sync",
    "saga.log.checkpoint.before_rename",
    "saga.action.before",
    "saga.action.after",
    "saga.compensation.before",
    "saga.compensation.after",
)

SAGA_POINTS = tuple(p for p in FAIL_POINTS if p.startswith("saga."))
RAFT_POINTS = tuple(p for p in FAIL_POINTS if p.startswith("raft."))

BUGS = ("lying_fsync", "forget_vote", "send_before_persist", "non_idempotent_apply")

# kind -> (required fields, optional fields), besides "at" and "kind".
FAULT_FIELDS: dict[str, tuple[tuple[str, ...], tuple[str, ...]]] = {
    "partition": (("groups",), ()),
    "heal": ((), ()),
    "link_down": (("from", "to"), ()),
    "link_up": (("from", "to"), ()),
    "isolate": (("node",), ()),
    "crash": (("node",), ("restart_after",)),
    "restart": (("node",), ()),
    "failpoint": (("node", "point"), ("action", "skip", "times", "probability_ppm")),
    "clear_failpoints": (("node",), ()),
    "disk": (("node",), ("write_error_ppm", "sync_error_ppm", "torn_write_ppm")),
    "network": ((), ("drop_ppm", "duplicate_ppm")),
    "partition_leader": ((), ("minority", "worker")),
    "crash_leader": ((), ("restart_after",)),
}


class PlanError(ValueError):
    """A plan that bb-chaos would reject."""


@dataclass
class Network:
    drop_ppm: int = 0
    duplicate_ppm: int = 0
    min_delay: int = 1
    max_delay: int = 1


@dataclass
class Disk:
    write_error_ppm: int = 0
    sync_error_ppm: int = 0
    torn_write_ppm: int = 0
    torn_power_loss: bool = True


@dataclass
class Sagas:
    count: int = 0
    accounts: int = 4
    initial_balance: int = 1000
    fail_ppm: int = 250_000
    first_start: int = 40
    start_every: int = 25


@dataclass
class Plan:
    seed: int = 1
    nodes: int = 5
    ticks: int = 2000
    settle_ticks: int = 4000
    election_ticks: int = 10
    heartbeat_ticks: int = 2
    compact_every: int = 0
    restart_delay: int = 25
    network: Network = field(default_factory=Network)
    disk: Disk = field(default_factory=Disk)
    sagas: Sagas = field(default_factory=Sagas)
    faults: list[dict[str, Any]] = field(default_factory=list)
    bugs: list[str] = field(default_factory=list)

    # --- serialisation ---------------------------------------------------------------------
    def to_dict(self) -> dict[str, Any]:
        d = asdict(self)
        d["faults"] = sorted((copy.deepcopy(f) for f in self.faults), key=lambda f: f["at"])
        return d

    def to_json(self, indent: int | None = None) -> str:
        return json.dumps(self.to_dict(), indent=indent, sort_keys=False)

    @classmethod
    def from_dict(cls, d: dict[str, Any]) -> "Plan":
        unknown = set(d) - {f for f in cls.__dataclass_fields__}
        if unknown:
            raise PlanError(f"unknown plan keys: {sorted(unknown)}")
        d = copy.deepcopy(d)
        plan = cls(
            **{k: v for k, v in d.items() if k not in ("network", "disk", "sagas", "faults", "bugs")},
            network=Network(**d.get("network", {})),
            disk=Disk(**d.get("disk", {})),
            sagas=Sagas(**d.get("sagas", {})),
            faults=list(d.get("faults", [])),
            bugs=list(d.get("bugs", [])),
        )
        plan.validate()
        return plan

    @classmethod
    def from_json(cls, text: str) -> "Plan":
        return cls.from_dict(json.loads(text))

    def copy(self) -> "Plan":
        return Plan.from_dict(self.to_dict())

    # --- validation (mirrors src/chaos/plan.cpp, so plans fail fast in Python) ------------
    def validate(self) -> None:
        if not 1 <= self.nodes <= 9:
            raise PlanError("nodes must be in [1, 9]")
        if not 1 <= self.heartbeat_ticks < self.election_ticks:
            raise PlanError("heartbeat_ticks must be in [1, election_ticks)")
        if not 1 <= self.network.min_delay <= self.network.max_delay:
            raise PlanError("need 1 <= min_delay <= max_delay")
        for name in ("drop_ppm", "duplicate_ppm"):
            _ppm(getattr(self.network, name), f"network.{name}")
        for name in ("write_error_ppm", "sync_error_ppm", "torn_write_ppm"):
            _ppm(getattr(self.disk, name), f"disk.{name}")
        _ppm(self.sagas.fail_ppm, "sagas.fail_ppm")
        if self.sagas.count > 0 and self.sagas.accounts < 2:
            raise PlanError("transfers need at least two accounts")
        for bug in self.bugs:
            if bug not in BUGS:
                raise PlanError(f"unknown bug {bug!r}")
        for i, fault in enumerate(self.faults):
            self._validate_fault(i, fault)

    def _endpoint(self, value: Any, where: str, worker: bool = True) -> None:
        if value == WORKER and worker:
            return
        if not isinstance(value, int) or isinstance(value, bool) or not 1 <= value <= self.nodes:
            raise PlanError(f"{where}: expected a node id in [1, {self.nodes}] or 'worker'")

    def _validate_fault(self, i: int, f: dict[str, Any]) -> None:
        where = f"faults[{i}]"
        kind = f.get("kind")
        if kind not in FAULT_FIELDS:
            raise PlanError(f"{where}.kind: unknown kind {kind!r}")
        if not isinstance(f.get("at"), int) or f["at"] < 0:
            raise PlanError(f"{where}.at: expected a non-negative integer")
        required, optional = FAULT_FIELDS[kind]
        extra = set(f) - {"at", "kind", *required, *optional}
        if extra:
            raise PlanError(f"{where}: unknown keys {sorted(extra)}")
        for name in required:
            if name not in f:
                raise PlanError(f"{where}.{name}: required")
        for name in ("node", "from", "to"):
            if name in f:
                self._endpoint(f[name], f"{where}.{name}")
        if kind == "partition":
            seen: set[Any] = set()
            for group in f["groups"]:
                for member in group:
                    self._endpoint(member, f"{where}.groups")
                    if member in seen:
                        raise PlanError(f"{where}.groups: endpoint listed in two groups")
                    seen.add(member)
        if kind == "failpoint":
            if f["point"] not in FAIL_POINTS:
                raise PlanError(f"{where}.point: unknown fail point {f['point']!r}")
            if f.get("action", "crash") not in ("off", "error", "crash"):
                raise PlanError(f"{where}.action: expected off, error or crash")
        if kind == "partition_leader":
            if "minority" in f and not 1 <= f["minority"] <= self.nodes - 1:
                raise PlanError(f"{where}.minority: must be in [1, nodes - 1]")
            if f.get("worker", "majority") not in ("minority", "majority"):
                raise PlanError(f"{where}.worker: expected minority or majority")
        for name in ("probability_ppm", "drop_ppm", "duplicate_ppm", "write_error_ppm", "sync_error_ppm",
                     "torn_write_ppm"):
            if name in f:
                _ppm(f[name], f"{where}.{name}")


def _ppm(value: Any, where: str) -> None:
    if not isinstance(value, int) or isinstance(value, bool) or not 0 <= value <= 1_000_000:
        raise PlanError(f"{where}: expected parts per million in [0, 1000000]")


# --- generation ----------------------------------------------------------------------------

PROFILES = ("partition", "crash", "disk", "saga", "storm", "mixed")


def generate(seed: int, profile: str = "mixed", *, nodes: int = 5, ticks: int = 2000, sagas: int = 20,
             bugs: list[str] | None = None) -> Plan:
    """A reproducible plan from (seed, profile).

    partition  split-brain elections: leader-targeted partitions, one-way link cuts, isolation;
    crash      node and leader crashes with quick restarts, under message loss;
    disk       device faults (EIO on write/sync, short writes) and crash-before/after-sync;
    saga       worker crashes at every saga fail point while the cluster churns;
    storm      election storm: tiny timeouts, long delays, restarts 1-3 ticks after crashes and
               random crash-before-fsync on every node (finds vote/ack durability bugs);
    mixed      all of the above at lower rates.
    """
    if profile not in PROFILES:
        raise PlanError(f"unknown profile {profile!r}; expected one of {PROFILES}")
    rng = Rng(seed ^ 0x43484F53_504C414E)  # "CHOSPLAN"
    plan = Plan(seed=seed, nodes=nodes, ticks=ticks, compact_every=24, bugs=list(bugs or []))
    plan.network = Network(drop_ppm=10_000, duplicate_ppm=5_000, min_delay=1, max_delay=3)
    plan.disk = Disk(torn_write_ppm=500_000)
    plan.sagas = Sagas(count=sagas, fail_ppm=250_000, first_start=30,
                       start_every=max(1, (ticks * 3 // 4) // max(1, sagas)))
    faults: list[dict[str, Any]] = []

    def nodes_pick() -> int:
        return rng.between(1, nodes)

    def pass_partition(t: int) -> int:
        k = rng.below(4)
        if k == 0:
            faults.append({"at": t, "kind": "partition_leader",
                           "worker": rng.choice(["minority", "majority"])})
        elif k == 1:
            a, b = nodes_pick(), nodes_pick()
            if a != b:
                faults.append({"at": t, "kind": "link_down", "from": a, "to": b})
        elif k == 2:
            faults.append({"at": t, "kind": "isolate", "node": nodes_pick()})
        else:
            ids = list(range(1, nodes + 1)) + [WORKER]
            cut = rng.between(1, len(ids) - 1)
            order = sorted(ids, key=lambda _: rng.next())
            faults.append({"at": t, "kind": "partition", "groups": [order[:cut], order[cut:]]})
        heal_at = t + rng.between(20, 250)
        faults.append({"at": heal_at, "kind": "heal"})
        return heal_at + rng.between(10, 120)

    def pass_crash(t: int) -> int:
        if rng.below(2) == 0:
            faults.append({"at": t, "kind": "crash_leader", "restart_after": rng.between(1, 60)})
        else:
            faults.append({"at": t, "kind": "crash", "node": nodes_pick(), "restart_after": rng.between(1, 60)})
        return t + rng.between(15, 120)

    def pass_disk(t: int) -> int:
        node = nodes_pick()
        if rng.below(2) == 0:
            faults.append({"at": t, "kind": "disk", "node": node, "write_error_ppm": rng.between(0, 30_000),
                           "sync_error_ppm": rng.between(0, 60_000), "torn_write_ppm": 500_000})
            faults.append({"at": t + rng.between(30, 200), "kind": "disk", "node": node})
        else:
            faults.append({"at": t, "kind": "failpoint", "node": node, "point": rng.choice(RAFT_POINTS),
                           "action": rng.choice(["crash", "error"]), "times": rng.between(1, 3)})
        return t + rng.between(20, 150)

    def pass_saga(t: int) -> int:
        faults.append({"at": t, "kind": "failpoint", "node": WORKER, "point": rng.choice(SAGA_POINTS),
                       "action": rng.choice(["crash", "crash", "error"]), "skip": rng.between(0, 5),
                       "times": rng.between(1, 2)})
        if rng.below(3) == 0:
            faults.append({"at": t + rng.between(5, 40), "kind": "crash", "node": WORKER,
                           "restart_after": rng.between(1, 40)})
        return t + rng.between(20, 120)

    passes = {"partition": [pass_partition], "crash": [pass_crash], "disk": [pass_disk],
              "saga": [pass_saga, pass_crash], "mixed": [pass_partition, pass_crash, pass_disk, pass_saga]}

    if profile == "storm":
        plan.election_ticks, plan.heartbeat_ticks, plan.restart_delay = 6, 2, 2
        plan.network = Network(drop_ppm=50_000, duplicate_ppm=0, min_delay=1, max_delay=6)
        for n in range(1, nodes + 1):
            faults.append({"at": 0, "kind": "failpoint", "node": n, "point": "raft.wal.before_sync",
                           "action": "crash", "times": 0, "probability_ppm": 30_000})
        t = 20
        while t < ticks:
            faults.append({"at": t, "kind": "crash", "node": nodes_pick(), "restart_after": rng.between(1, 3)})
            t += rng.between(3, 15)
    else:
        if profile == "crash":
            plan.network.drop_ppm = 30_000
        if profile in ("disk", "mixed"):
            plan.disk.sync_error_ppm = 1_000
        t = rng.between(60, 150)
        options = passes[profile]
        while t < ticks - 50:
            t = rng.choice(options)(t)
    plan.faults = [f for f in faults if f["at"] < ticks]
    plan.validate()
    return plan
