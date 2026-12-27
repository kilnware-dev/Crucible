"""Reviewed test claims, stable specification anchors, and quick witness selection.

A claim is an observable slice of a provision, not a proof of every program
covered by that provision. No mapping is inferred from filenames or audit TSVs.
"""
from dataclasses import dataclass
from collections import Counter
from pathlib import Path
import re
import tomllib

CLAIM_ID = re.compile(r"[a-z][a-z0-9]*(?:-[a-z0-9]+)*")
ANCHOR = re.compile(r"prov:[a-z][a-z0-9]*(?:-[a-z0-9]+)*")


class ProofError(ValueError):
    pass


@dataclass(frozen=True)
class Claim:
    anchor: str
    guarantee: str
    smoke: tuple[str, ...]


def case_claims(case):
    return case[7] if len(case) > 7 else ()


def claims_for(cases):
    return {claim for case in cases for claim in case_claims(case)}


def load_claims(path, cases):
    # Legacy test roots without metadata remain valid.
    if not path.is_file():
        if claims_for(cases):
            raise ProofError("proof metadata exists but proofs.toml is missing")
        return {}
    try:
        table = tomllib.loads(path.read_text(encoding="utf-8"))
    except (OSError, UnicodeError, tomllib.TOMLDecodeError) as exc:
        raise ProofError(f"{path}: {exc}") from exc
    if set(table) != {"claims"} or not isinstance(table["claims"], dict):
        raise ProofError(f"{path}: expected [claims.ID] tables")
    by_id = {case[0]: case for case in cases}
    result = {}
    for key, entry in table["claims"].items():
        if not CLAIM_ID.fullmatch(key) or not isinstance(entry, dict) or set(entry) != {"anchor", "guarantee", "smoke"}:
            raise ProofError(f"{key}: claim needs a stable ID, anchor, guarantee, smoke")
        anchor, guarantee, smoke = entry["anchor"], entry["guarantee"], entry["smoke"]
        if not isinstance(anchor, str) or not ANCHOR.fullmatch(anchor):
            raise ProofError(f"{key}: invalid provision anchor")
        if not isinstance(guarantee, str) or not guarantee.strip():
            raise ProofError(f"{key}: guarantee must describe an observable claim")
        if (not isinstance(smoke, list) or not smoke or
                any(not isinstance(s, str) or not s for s in smoke) or len(set(smoke)) != len(smoke)):
            raise ProofError(f"{key}: smoke must be a nonempty list of distinct full test IDs")
        for witness in smoke:
            case = by_id.get(witness)
            if case is None:
                raise ProofError(f"{key}: unknown smoke witness {witness}")
            if case[5] != "conformance" or key not in case_claims(case):
                raise ProofError(f"{key}: smoke witness {witness} must map to this conformance claim")
        result[key] = Claim(anchor, guarantee, tuple(smoke))
    for case in cases:
        for key in case_claims(case):
            if key not in result:
                raise ProofError(f"{case[0]}: unknown proof claim {key}")
            if case[5] != "conformance":
                raise ProofError(f"{case[0]}: only conformance tests may claim specification coverage")
    return result


def validate_anchors(claims, spec):
    # spec may be the Cinnabar repository or docs/spec directory.
    sections = spec / "docs" / "spec" / "sections"
    if not sections.is_dir():
        sections = spec / "sections"
    if not sections.is_dir():
        raise ProofError(f"{spec}: expected Cinnabar specification sections")
    counts = Counter()
    all_labels = Counter()
    provision_labels = re.compile(r"\\provision\s*\\label\{(prov:[^}]+)\}")
    for source in sorted(sections.glob("*.tex")):
        try:
            content = source.read_text(encoding="utf-8")
        except (OSError, UnicodeError) as exc:
            raise ProofError(f"{source}: {exc}") from exc
        counts.update(provision_labels.findall(content))
        all_labels.update(re.findall(r"\\label\{(prov:[^}]+)\}", content))
    for key, claim in claims.items():
        if counts[claim.anchor] != 1:
            raise ProofError(f"{key}: provision anchor {claim.anchor} occurs {counts[claim.anchor]} times")
        if all_labels[claim.anchor] != 1:
            raise ProofError(f"{key}: label {claim.anchor} reused outside its provision")


def select_quick(cases, claims):
    selected = claims_for(cases)
    ids = {w for key in selected for w in claims[key].smoke}
    smoke = [case for case in cases if case[0] in ids]
    # Some claims have several independent witnesses, e.g. positive and
    # rejection. Missing *any* witness means incomplete quick evidence.
    present = {case[0] for case in smoke}
    incomplete = {key: tuple(w for w in claims[key].smoke if w not in present)
                  for key in sorted(selected)}
    return smoke, {key: missing for key, missing in incomplete.items() if missing}


def drill_down(cases, smoke, failed):
    failed_claims = claims_for(case for case in smoke if case[0] in failed)
    smoke_ids = {case[0] for case in smoke}
    finer = [case for case in cases if case[0] not in smoke_ids and
             failed_claims.intersection(case_claims(case))]
    return failed_claims, finer


def report(cases, claims):
    conformance = [case for case in cases if case[5] == "conformance"]
    mapped = sum(bool(case_claims(case)) for case in conformance)
    print(f"Reviewed claims: {len(claims_for(cases))}; test mappings: "
          f"{mapped}/{len(conformance)} conformance tests; "
          f"{len(conformance)-mapped} unmapped (still in full suite)")
    for claim_id in sorted(claims_for(cases)):
        claim = claims[claim_id]
        count = sum(claim_id in case_claims(case) for case in cases)
        print(f"{claim_id} [{claim.anchor}] ({count} mapped): {claim.guarantee}")
