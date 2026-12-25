#!/usr/bin/env python3
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Compile Magi (mali-wddm) docs/facts/data/*.yaml into a verified NAGI-TKF v1-rc1 (.ntkf) container.

Uses the local nagi-tkf Python package (located via NAGI_TKF_ROOT env var or the sister
P:/BC-250/scratch/t39/nagi-tkf workspace) to produce a deterministic, self-verifying,
Merkle-hashed NAGI-TKF epistemic memory container with Magi subsystem hubs and exact-rational
measurements.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import pathlib
import sys
from typing import Sequence

MAGI_SUBSYSTEM_HUBS = (
    "rk3562",
    "mali-g52",
    "bifrost",
    "vop",
    "mipi-dsi",
    "drm-logo",
    "gop",
    "edk2",
    "uefi",
    "acpi",
    "psci",
    "el2",
    "fdt",
    "u-boot",
    "fastboot",
    "sdhci",
    "op-tee",
    "wddm",
    "magikmd",
    "arm64",
)


def _locate_nagi_tkf_root() -> pathlib.Path | None:
    candidates = []
    env_root = os.environ.get("NAGI_TKF_ROOT")
    if env_root:
        candidates.append(pathlib.Path(env_root))
    candidates.extend([
        pathlib.Path(r"P:\BC-250\scratch\t39\nagi-tkf"),
        pathlib.Path(__file__).resolve().parents[3] / "nagi-tkf",
    ])
    for cand in candidates:
        if (cand / "src" / "nagi_tkf" / "core.py").is_file() and (
            cand / "tools" / "facts_yaml_to_ntkf.py"
        ).is_file():
            return cand
    return None


def export_mali_wddm_ntkf(
    facts_dir: pathlib.Path,
    out_path: pathlib.Path,
    *,
    profile_name: str = "semantic",
    rank: int = 16,
    max_concepts: int = 384,
) -> dict:
    tkf_root = _locate_nagi_tkf_root()
    if tkf_root is None:
        raise RuntimeError(
            "NAGI-TKF library not found. Set NAGI_TKF_ROOT to a nagi-tkf checkout."
        )

    sys.path.insert(0, str(tkf_root / "src"))
    sys.path.insert(0, str(tkf_root / "tools"))

    import facts_yaml_to_ntkf as fy  # type: ignore
    from nagi_tkf import core as tc  # type: ignore
    from nagi_tkf import epistemic_kernel as ek  # type: ignore
    from nagi_tkf import quantities as qmod  # type: ignore

    # Bind Magi-specific subsystem hubs before compilation.
    orig_hubs = fy._SUBSYSTEM_HUBS
    fy._SUBSYSTEM_HUBS = MAGI_SUBSYSTEM_HUBS
    try:
        verified, encoded = fy.compile_facts_dir_to_ntkf(
            facts_dir,
            rank=rank,
            max_concepts=max_concepts,
            profile=tc.PROFILE_BY_NAME[profile_name],
        )
    finally:
        fy._SUBSYSTEM_HUBS = orig_hubs

    # Re-tag root identity and graph KOBJ axiom to mali-wddm while keeping canonical symbol order
    # and full decode/Merkle verification.
    sym_set = set(verified.symbols)
    old_root_label = verified.symbols[verified.nodes[0].label_sym_id]
    old_root_title = verified.symbols[verified.nodes[0].title_sym_id]
    new_root_label = "doc:mali-wddm-facts"
    new_root_title = "Magi (mali-wddm) Verified Hardware, Firmware and Driver Facts Graph"
    sym_set.discard(old_root_label)
    sym_set.discard(old_root_title)
    sym_set.add(new_root_label)
    sym_set.add(new_root_title)
    new_syms = sorted(sym_set, key=lambda s: s.encode("utf-8"))
    old_to_new = {
        idx: new_syms.index(
            new_root_label
            if s == old_root_label
            else (new_root_title if s == old_root_title else s)
        )
        for idx, s in enumerate(verified.symbols)
    }

    new_artifacts = [
        tc.ArtifactRec(
            a.art_id, a.role, a.flags, a.byte_len, a.sha256, old_to_new[a.name_sym_id]
        )
        for a in verified.artifacts
    ]
    new_nodes = [
        tc.NodeRec(
            nd.node_id,
            nd.kind,
            nd.flags,
            nd.depth,
            nd.parent_id,
            tc.NONE_U32 if nd.label_sym_id == tc.NONE_U32 else old_to_new[nd.label_sym_id],
            tc.NONE_U32 if nd.title_sym_id == tc.NONE_U32 else old_to_new[nd.title_sym_id],
            nd.art_id,
            nd.src_byte_start,
            nd.src_byte_end,
            nd.tok_offset,
            nd.tok_len,
            nd.math_offset,
            nd.math_len,
        )
        for nd in verified.nodes
    ]
    new_tokens = [
        t if (t & tc.TOKEN_MATH_BIT) else old_to_new[t] for t in verified.tokens
    ]
    sm = verified.sym_matrix
    sm_indptr = [0]
    sm_sid = []
    sm_freq = []
    for nid in range(sm.num_nodes):
        row = sorted(
            (old_to_new[sm.sym_id[i]], sm.freq[i])
            for i in range(sm.indptr[nid], sm.indptr[nid + 1])
        )
        for sid, fr in row:
            sm_sid.append(sid)
            sm_freq.append(fr)
        sm_indptr.append(len(sm_sid))
    new_sm = tc.SymMatrixCSR(
        sm.num_nodes, len(new_syms), tuple(sm_indptr), tuple(sm_sid), tuple(sm_freq)
    )

    rel = verified.relations
    remapped_rels = []
    for i in range(len(rel.head_node)):
        tin = rel.tail_is_node[i]
        tid = rel.tail_id[i] if tin else old_to_new[rel.tail_id[i]]
        sc = rel.scope_node[i]
        sc_sort = 0 if sc == tc.NONE_U32 else sc + 1
        remapped_rels.append(
            (rel.head_node[i], rel.rel_type[i], int(tin), tid, sc_sort, rel.weight[i])
        )
    remapped_rels.sort()
    new_rels = tc.RelationTensor(
        head_node=tuple(r[0] for r in remapped_rels),
        rel_type=tuple(r[1] for r in remapped_rels),
        tail_is_node=tuple(bool(r[2]) for r in remapped_rels),
        tail_id=tuple(r[3] for r in remapped_rels),
        scope_node=tuple(tc.NONE_U32 if r[4] == 0 else r[4] - 1 for r in remapped_rels),
        weight=tuple(r[5] for r in remapped_rels),
    )

    fac = verified.factor
    if fac.num_concepts > 0:
        col_pairs = sorted(
            (old_to_new[cid], old_col) for old_col, cid in enumerate(fac.concept_sym_ids)
        )
        new_cids = tuple(cid for cid, _ in col_pairs)
        old_to_new_col = {old_col: new_col for new_col, (_, old_col) in enumerate(col_pairs)}
        new_qv = bytearray()
        for _, old_col in col_pairs:
            new_qv.extend(fac.q_v[old_col * fac.rank : (old_col + 1) * fac.rank])
        new_res = sorted(
            (nid, old_to_new_col[col], val)
            for nid, col, val in zip(fac.res_node, fac.res_concept, fac.res_q16)
        )
        new_fac = tc.FactorTensor(
            num_nodes=fac.num_nodes,
            num_concepts=fac.num_concepts,
            rank=fac.rank,
            concept_sym_ids=new_cids,
            sigma=fac.sigma,
            s_u=fac.s_u,
            s_v=fac.s_v,
            q_u=fac.q_u,
            q_v=bytes(new_qv),
            res_scale=fac.res_scale,
            res_node=tuple(r[0] for r in new_res),
            res_concept=tuple(r[1] for r in new_res),
            res_q16=tuple(r[2] for r in new_res),
            energy_retained_pct=fac.energy_retained_pct,
            frob_rel_err=fac.frob_rel_err,
        )
    else:
        new_fac = fac

    new_kobjs = []
    for kobj in verified.knowledge_records:
        d = kobj.to_dict()
        if d.get("record_id") == "ax:amdgpu_wddm_facts_graph":
            d["record_id"] = "ax:mali_wddm_facts_graph"
            d["title"] = "Magi (mali-wddm) verified hardware, firmware and driver facts graph"
            d["statement"]["domain"] = "mali_wddm_facts"
            new_kobjs.append(ek.KnowledgeRecord.from_dict(d))
        else:
            new_kobjs.append(kobj)

    magi_doc = tc.TKFDocument(
        artifacts=new_artifacts,
        symbols=new_syms,
        nodes=new_nodes,
        tokens=new_tokens,
        math_exprs=verified.math_exprs,
        mast_nodes=verified.mast_nodes,
        edges=verified.edges,
        hyperedges=verified.hyperedges,
        sym_matrix=new_sm,
        features=verified.features,
        coverage=verified.coverage,
        profile=verified.profile,
        relations=new_rels,
        factor=new_fac,
        edge_roles=verified.edge_roles,
        knowledge_records=tuple(new_kobjs),
        embed_boot=True,
    )
    encoded_magi = tc.encode_tkf(magi_doc)
    reverified = tc.decode_tkf(encoded_magi)
    quantities = qmod.extract_quantities(reverified)

    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_bytes(encoded_magi)
    return {
        "status": "COMPILED_AND_VERIFIED",
        "format": "NAGI-TKF v1-rc1",
        "profile": tc.PROFILE_NAMES[reverified.profile],
        "out": str(out_path),
        "bytes": len(encoded_magi),
        "sha256": hashlib.sha256(encoded_magi).hexdigest(),
        "root_merkle_sha256": reverified.root_merkle_sha256.hex(),
        "artifacts": len(reverified.artifacts),
        "nodes": len(reverified.nodes),
        "symbols": len(reverified.symbols),
        "edges": len(reverified.edges.dst),
        "relations": len(reverified.relations.head_node),
        "fact_concepts": reverified.factor.num_concepts,
        "fact_rank": reverified.factor.rank,
        "kobj_count": len(reverified.knowledge_records),
        "quantities_total": len(quantities),
    }


def main(argv: Sequence[str] | None = None) -> int:
    repo = pathlib.Path(__file__).resolve().parents[2]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--facts-dir",
        type=pathlib.Path,
        default=repo / "docs" / "facts" / "data",
    )
    parser.add_argument(
        "--out",
        type=pathlib.Path,
        default=repo / "docs" / "facts" / "mali-wddm-facts.ntkf",
    )
    parser.add_argument("--profile", choices=("semantic", "verbatim"), default="semantic")
    parser.add_argument("--rank", type=int, default=16)
    args = parser.parse_args(argv)

    summary = export_mali_wddm_ntkf(
        args.facts_dir,
        args.out,
        profile_name=args.profile,
        rank=args.rank,
    )
    print(json.dumps(summary, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
