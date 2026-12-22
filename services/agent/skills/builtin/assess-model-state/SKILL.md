---
name: assess-model-state
description: Read-only health check of the open model — describe, measure, overlap, interference, interface_check, verify_battery — before editing or declaring done.
inject: auto
triggers:
  keywords: [model health check, geometry sanity check, state of this model, what is wrong with the model, what's wrong with the model, inspect the part, inspect the assembly, review the part, check the part, check the model, check the assembly, verify the geometry, model problems, geometry errors]
  tools: [verify_battery, check_feature_overlap, interface_check]
  phases: [part_verify]
---

# Assess Model State

Read-only pass. Prefer this before large edits and always before "done".

If not already available, call `enable_tools(tools=["list_parts", "describe_part", "describe_sketch", "describe_assembly", "measure_part", "query_geometry", "check_interference"])` and wait for it to succeed before using them; mode and role restrictions still apply.

## Sequence

1. Scope: `list_parts()` — which docs are open? Pick the target `doc_id`.
2. Narrative geometry:
   - Part: `describe_part(doc_id)` (and `describe_sketch` if sketch-heavy)
   - Assembly: `describe_assembly(doc_id)` reads the current mate-solve status;
     report unresolved mates rather than running `solve_mates` in a read-only pass
3. Metrics: `measure_part` / `query_geometry` for critical dims.
4. Structure checks:
   - `check_feature_overlap(doc_id)` on parts
   - `check_interference(doc_id)` on multi-body/assembly
   - `interface_check(doc_id)` for alignment (patterns, coaxiality, flush faces)
5. Run `verify_battery(doc_id=doc_id)`. Report verdicts only for checks in scores. Distinguish informational readings and skipped checks. Verify fit, loads and manufacturing separately when required.
6. Summarize: what is healthy, what blocks shipping, what to fix next (ordered).

## Rules

- Do not mutate geometry in an assess pass unless the user asked for fixes.
- Verify-before-done still applies when assessment is the last step of a build.
- Cite tool evidence; never invent masses, clearances, or pass/fail.

## Deeper docs

- `cad_guide('review')`, `cad_guide('verify')`, `cad_guide('gsl')`
