"""Independent invariant checkers over a bb-chaos trace.

The simulator checks its invariants in C++ while it runs; these re-derive them from the trace
alone (a second implementation sharing no code with the first), so a bug in either checker
shows up as a disagreement. Trace events used:

  leader {node, term, last_index} a node became leader of term, with this much log
  stepdown {node, term}          it stopped leading
  apply {node, index, term, hash} a node applied an entry; hash = bank state after it
  restore {node, index, hash}    a node installed a snapshot
  crash / restart {node}         process lifecycle
  final {node, applied, hash, balances}   end state (balances are deltas from the start)
  effect {key, kind, account, delta}      the converged bank's ledger
  saga_final {id, status, from, to, amount, reject}
  summary {stats: {settled, ...}}
"""

from __future__ import annotations

from collections import Counter, defaultdict
from dataclasses import dataclass
from typing import Any, Iterable

TERMINAL = ("completed", "compensated")


@dataclass(frozen=True)
class Violation:
    code: str
    detail: str

    def __str__(self) -> str:
        return f"{self.code}: {self.detail}"


def election_safety(events: Iterable[dict[str, Any]]) -> list[Violation]:
    """At most one leader per term."""
    leader_of: dict[int, Any] = {}
    out = []
    for e in events:
        if e.get("ev") != "leader":
            continue
        prev = leader_of.setdefault(e["term"], e["node"])
        if prev != e["node"]:
            out.append(Violation("election_safety", f"nodes {prev} and {e['node']} both led term {e['term']}"))
    return out


def leader_completeness(events: Iterable[dict[str, Any]]) -> list[Violation]:
    """A newly elected leader holds every entry applied anywhere before it won. The trace gives
    the leader's log length and the term of its entry at the highest applied index; by Log
    Matching that term identifies the entire prefix, so comparing it with the term that was
    applied there checks every committed entry."""
    out = []
    max_applied = 0
    term_at: dict[int, int] = {}
    for e in events:
        ev = e.get("ev")
        if ev == "apply":
            if "term" in e:
                term_at.setdefault(e["index"], e["term"])
            max_applied = max(max_applied, e["index"])
        elif ev == "restore":
            max_applied = max(max_applied, e["index"])
        elif ev == "leader" and "last_index" in e:
            if e["last_index"] < max_applied:
                out.append(Violation("leader_completeness", f"leader {e['node']} of term {e['term']} ends at "
                                                            f"{e['last_index']} but index {max_applied} was applied"))
                continue
            index, term = e.get("applied_index", 0), e.get("term_at_applied", 0)
            if index and term and index in term_at and term_at[index] != term:
                out.append(Violation("leader_completeness", f"leader {e['node']} of term {e['term']} holds an "
                                                            f"entry of term {term} at index {index}, but one of term "
                                                            f"{term_at[index]} was applied there"))
    return out


def state_machine_safety(events: Iterable[dict[str, Any]]) -> list[Violation]:
    """Every node's state after index i is the same; each node applies without gaps."""
    hash_at: dict[int, str] = {}
    last: dict[Any, int | None] = defaultdict(lambda: None)
    out = []
    for e in events:
        ev = e.get("ev")
        if ev in ("crash", "restart"):
            last[e["node"]] = None  # a restarted node resumes from its snapshot
            continue
        if ev not in ("apply", "restore"):
            continue
        node, index, h = e["node"], e["index"], e["hash"]
        if ev == "apply" and last[node] is not None and index != last[node] + 1:
            out.append(Violation("state_machine_safety", f"node {node} applied {index} after {last[node]}"))
        last[node] = index
        if index == 0:
            continue
        prev = hash_at.setdefault(index, h)
        if prev != h:
            out.append(Violation("state_machine_safety",
                                 f"node {node} has state {h} after index {index}, another node had {prev}"))
    return out


def durability_and_convergence(events: list[dict[str, Any]]) -> list[Violation]:
    """Nothing applied anywhere is lost, and every node ends in the same state."""
    out = []
    applied = [e for e in events if e.get("ev") in ("apply", "restore")]
    finals = [e for e in events if e.get("ev") == "final"]
    if not finals:
        return [Violation("convergence", "no node reported a final state")]
    hash_at = {}
    for e in applied:
        hash_at.setdefault(e["index"], e["hash"])
    max_applied = max((e["index"] for e in applied), default=0)
    ref = finals[0]
    for f in finals:
        if (f["applied"], f["hash"], f["balances"]) != (ref["applied"], ref["hash"], ref["balances"]):
            out.append(Violation("convergence", f"node {f['node']} ends at {f['applied']}/{f['hash']}, "
                                                f"node {ref['node']} at {ref['applied']}/{ref['hash']}"))
        if f["applied"] < max_applied:
            out.append(Violation("durability", f"index {max_applied} was applied but node {f['node']} ends at "
                                               f"{f['applied']}"))
        if f["applied"] in hash_at and hash_at[f["applied"]] != f["hash"]:
            out.append(Violation("durability", f"node {f['node']} ends at index {f['applied']} with a state that "
                                               f"differs from the one first applied there"))
    return out


def saga_outcomes(events: list[dict[str, Any]]) -> list[Violation]:
    """exactly_once, conservation, saga_atomicity and liveness of the transfer sagas."""
    out = []
    effects = [e for e in events if e.get("ev") == "effect"]
    sagas = [e for e in events if e.get("ev") == "saga_final"]
    finals = [e for e in events if e.get("ev") == "final"]
    summary = next((e for e in events if e.get("ev") == "summary"), None)
    if summary is not None and not summary["stats"]["settled"]:
        out.append(Violation("liveness", "the settle phase did not reach quiescence"))
    if not sagas:
        return out
    seen = Counter((e["key"], e["kind"]) for e in effects)
    for (key, kind), n in sorted(seen.items()):
        if n > 1:
            out.append(Violation("exactly_once", f"{'forward' if kind == 'F' else 'revoke'} effect {key} applied "
                                                 f"{n} times"))
    balances: dict[str, int] = defaultdict(int)
    for e in effects:
        balances[e["account"]] += e["delta"]
    if finals and {k: v for k, v in finals[0]["balances"].items() if v} != {k: v for k, v in balances.items() if v}:
        out.append(Violation("saga_atomicity", "the ledger does not add up to the final balances"))
    # A transfer in flight has debited without crediting; conservation and per-account outcomes
    # are only judged once every saga is terminal (otherwise liveness already failed).
    all_terminal = all(s["status"] in TERMINAL for s in sagas)
    if all_terminal and sum(balances.values()) != 0:
        out.append(Violation("conservation", f"money created or destroyed: net {sum(balances.values())}"))
    expected: dict[str, int] = defaultdict(int)
    for s in sagas:
        if s["status"] not in TERMINAL:
            out.append(Violation("liveness", f"saga {s['id']} ended {s['status']}"))
            continue
        net = {step: seen[(f"{s['id']}/{step}", "F")] - seen[(f"{s['id']}/{step}", "R")]
               for step in ("debit", "credit")}
        if s["status"] == "completed":
            if s["reject"]:
                out.append(Violation("saga_atomicity", f"{s['id']} completed although confirm rejects it"))
            if net != {"debit": 1, "credit": 1}:
                out.append(Violation("saga_atomicity", f"{s['id']} completed with net effects {net}"))
            expected[s["from"]] -= s["amount"]
            expected[s["to"]] += s["amount"]
        elif net != {"debit": 0, "credit": 0}:
            out.append(Violation("saga_atomicity", f"{s['id']} compensated with net effects {net}"))
    for account in sorted(set(expected) | set(balances)) if all_terminal else ():
        if expected[account] != balances[account]:
            out.append(Violation("saga_atomicity", f"account {account} moved {balances[account]}, saga outcomes "
                                                   f"imply {expected[account]}"))
    return out


def check(events: list[dict[str, Any]]) -> list[Violation]:
    """Every independent check."""
    return (election_safety(events) + leader_completeness(events) + state_machine_safety(events) + durability_and_convergence(events)
            + saga_outcomes(events))


# --- scenario coverage ---------------------------------------------------------------------

def leadership(events: Iterable[dict[str, Any]]) -> dict[str, Any]:
    """What the elections looked like: terms led, and the worst overlap of self-believed
    leaders (split brain is legal across terms; two leaders of ONE term is not)."""
    leading: dict[Any, int] = {}
    max_overlap = 0
    overlap_terms: list[tuple[int, ...]] = []
    terms = set()
    for e in events:
        ev = e.get("ev")
        if ev == "leader":
            leading[e["node"]] = e["term"]
            terms.add(e["term"])
            if len(leading) > 1:
                overlap_terms.append(tuple(sorted(leading.values())))
            max_overlap = max(max_overlap, len(leading))
        elif ev == "stepdown" or (ev == "crash" and e.get("node") in leading):
            leading.pop(e["node"], None)
    return {"terms_led": len(terms), "max_concurrent_leaders": max_overlap, "split_brains": overlap_terms}
