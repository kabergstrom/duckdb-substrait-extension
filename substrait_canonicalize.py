#!/usr/bin/env python3
"""Prototype canonicalization of substrait JSON for cache-key hashing.

Investigation findings (Task #7 / materialization-caching use case):

  1. Emission is DETERMINISTIC: get_substrait_json on the same query twice yields
     byte-identical output.
  2. Column references are RELATIVE/positional (Expression.selection.directReference
     .structField field indices into the operator input), NOT absolute binder table
     indices. So a logical subgraph's references do not depend on where it sits in a
     larger plan -- good for cross-query subgraph matching.
  3. The only non-canonical instabilities for two logically-equal subgraphs are:
       (a) function anchors are assigned in encounter order, and
       (b) the root output names (aliases) differ.
     Stripping (b) and remapping (a) by function name makes alias/whitespace-
     equivalent queries hash-equal.
  4. NOT handled (deeper semantic normalization, left to the caching layer):
     commutative operand reordering (a+b vs b+a), associativity, predicate
     reordering, constant folding differences, join-order, etc.

Use canonical_key(plan_json) as a stable cache key for a substrait subgraph.
"""
import json, hashlib


def _function_anchor_names(plan):
    names = {}
    for e in plan.get("extensions", []):
        if "extensionFunction" in e:
            ef = e["extensionFunction"]
            names[ef["functionAnchor"]] = ef["name"]
    return names


def canonicalize(plan, *, keep_root_names=False):
    """Return a canonical, JSON-serializable form of a substrait plan/subgraph.

    - function references are replaced by their function name (anchor-order independent)
    - non-root output `names` (aliases) are dropped
    - the extensions/extensionUrns/version envelope is dropped (anchor bookkeeping)
    """
    anchors = _function_anchor_names(plan)

    def rec(o, at_root):
        if isinstance(o, dict):
            out = {}
            for k, v in o.items():
                if k == "names" and not (at_root and keep_root_names):
                    continue
                if k == "functionReference":
                    out[k] = "fn:" + anchors.get(v, str(v))
                    continue
                out[k] = rec(v, at_root and k in ("root", "relations"))
            return out
        if isinstance(o, list):
            return [rec(x, at_root) for x in o]
        return o

    c = rec(plan, True)
    for envelope in ("extensions", "extensionUrns", "version"):
        c.pop(envelope, None)
    return c


def canonical_key(plan):
    """Stable hex cache key for a substrait plan/subgraph (alias/anchor independent)."""
    canon = json.dumps(canonicalize(plan), sort_keys=True, separators=(",", ":"))
    return hashlib.sha256(canon.encode()).hexdigest()


if __name__ == "__main__":
    import sys
    plan = json.load(open(sys.argv[1])) if len(sys.argv) > 1 else json.load(sys.stdin)
    print(canonical_key(plan))
