---
name: recapture-phase-lifecycle
description: >-
  Enforces the mandatory protocol for opening, executing, verifying, and closing any
  phase or subphase of ReCapture's evolution in plan_Actualizacion.md using
  ESTADO_ACTUALIZACION.md as the live state tracker.
---

# ReCapture Phase Lifecycle

Use this workflow at the start and end of every subphase in `plan_Actualizacion.md`.

## 1. Open Subphase

1. Read `ESTADO_ACTUALIZACION.md` to confirm:
   - The active phase/subphase and any pending prerequisites.
   - The current baseline tag (`baseline-v1.0.2`) and recorded reference metrics.
   - Previously locked architectural decisions.
2. Read the exact target subphase section in `plan_Actualizacion.md` (including *"Qué investigar e informarse antes de empezar"*, *"Trampas conocidas"*, and acceptance criteria).
3. Inspect only the source files relevant to that subphase.
4. Draft a **strictly scoped plan** covering only the active subphase; never pull future-phase features into the hot path.

## 2. Implement Under Invariants

- Respect `AGENTS.md` (zero-bloat, zero-copy GPU path, dual-platform parity) and all applicable `.agents/rules/*.md` files.
- Keep `baseline-v1.0.2` (and `v*` release tags) untouched unless explicitly cutting a release.

## 3. Verify Before Closing

1. Activate the `verify-build-and-probe` skill and run all build, signing, and telemetry checks for the affected platform(s).
2. Compare frame drops, audio underruns/overruns, frametime/latency, CPU%, and RSS against `baseline-v1.0.2` in `ESTADO_ACTUALIZACION.md`.
3. Do **not** close the subphase if regressions exist or required acceptance tests remain unverified.

## 4. Close Subphase

1. Create or update a Walkthrough artifact documenting:
   - Files changed and architectural summary.
   - Exact build and probe commands run and their observed outputs.
   - Any hardware limitations or pending manual tests on the remote platform.
2. Update `ESTADO_ACTUALIZACION.md`:
   - Mark the subphase complete, advance the active subphase pointer, record new metrics/decisions, and link the Walkthrough.
