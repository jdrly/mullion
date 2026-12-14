# Choose changes for SWTOR and put its defaults in an application profile

Status: accepted, 2026-12-14.

## Context

The fork runs SWTOR's Direct3D 12 client on Apple Silicon. Taking a whole upstream release can change what the
game sees and invalidate every player's shader cache ([ADR 0003](0003-shader-cache-keyed-on-codegen.md)).
Changing a generic device default for SWTOR also changes the answers other applications and tests get.

## Decision

Choose upstream changes for a concrete benefit to SWTOR. Prefer a narrow port through the fork's own pull request.
Keep the [batch procedure](../upstream.md) for a batch the maintainer explicitly chooses. The rules for
[obvious defects](0005-the-fork-fixes-upstreams-defects-itself.md) and for keeping changes here still apply.

Use the existing built-in profiles for game defaults. Match the whole final filename `swtor_RC2.exe` without
regard to case, alone or after either path separator. A user setting wins over a profile. An explicit feature
variable wins over both. Keep the generic fallback for applications without a setting.

## Consequences

The first profile sets `d3d12.raytracing = False`. This gives the game the existing
`MULLION_D3D12_RAYTRACING=0` capability report without setting an environment variable or changing shader
conversion. A title that checks for ray tracing can then skip its ray tracing pipelines. OPTIONS5 reports no
support, so the existing feature-level query cannot offer 12_2. A device below 12_1 keeps its lower limit.

Setting `MULLION_D3D12_RAYTRACING=1` restores tier 1.1. The [switch table](../README.md#switches) gives the full
order. A built-in config log records the default even when overridden, so the device logs when the configuration
actually turns ray tracing off.
