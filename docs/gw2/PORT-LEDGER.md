# Port ledger

Three branches of my Mullion fork each carry one game's driver:

| Branch | Owns |
|---|---|
| `gw2-on-mac` | Guild Wars 2, Direct3D 11 |
| `swtor-arm64` | SWTOR, Direct3D 12 |
| `nw-on-mac` | New World, Direct3D 12 |

They share code, and I don't merge them into each other: [ADR 0002](adr/0002-no-gw2-switches.md) rules out switches,
so a branch can't carry another game's changes turned off. A fix crosses as a cherry-pick, and this ledger says which
have crossed, so that none is forgotten. `swtor-on-mac` isn't part of the split and has no column.

## The rules

1. **Every pull request into this branch that touches a shared path adds a row here.** The shared paths are
   `src/mullion`, `src/winemetal`, `src/airconv` and `src/util`.
2. **The row has a disposition for each sibling**, one of three:
   - `ported <sha>`: the commit on the sibling that has it.
   - `not needed: <reason>`: why that game can do without it.
   - `owed: <issue>`: it should cross and hasn't. The issue is where the port is tracked.
3. **A port is `git cherry-pick -x`**, one commit for one commit, so its message names where it came from.
4. **The first port of an upstream fix wins.** The first branch to port it settles how. The others cherry-pick that
   port and don't make their own from upstream.
5. **Each branch's owner lands the ports on it.** From here I record what is owed and don't push to a sibling. When a
   port lands, `owed` becomes `ported <sha>` with the next pull request into this branch.

A row names its change by the issue and the title, because the commit has no SHA before the merge. A change ported
from a sibling or from upstream names that commit too.

## The ledger

Newest first. It starts with #687. `swtor-arm64` left this branch at `08d5d969`, and `nw-on-mac` shares only upstream's
history with it. What either side changed before the ledger has no row, so a missing row for it says nothing. This lists
what this branch has changed in the shared paths since `swtor-arm64` left:

```
git log --oneline 08d5d969..ab376dd6 -- src/mullion src/winemetal src/airconv src/util
```

| Change | `swtor-arm64` | `nw-on-mac` |
|---|---|---|
| [#734](https://github.com/jdrly/gw2-on-mac/issues/734) Mullion (D3D11/Metal 4): LSE arm64ec build, chunk CB ring, deferred bindings, sampler flags, and lazy recipe journal | not needed: D3D12 has command lists, descriptors and a pipeline store of its own, and what it shares, the array bit of a view's key and the guard on empty residency commits, only saves CPU time. `build-arm64ec.txt` is no shared path, but its `-mcpu=apple-m1` is a commit of its own and would help there too | not needed: D3D12 has command lists, descriptors and a pipeline store of its own, and what it shares, the array bit of a view's key and the guard on empty residency commits, only saves CPU time. `build-arm64ec.txt` is no shared path, but its `-mcpu=apple-m1` is a commit of its own and would help there too |
| [#732](https://github.com/jdrly/gw2-on-mac/issues/732) Mullion (AIRConv): Safe static-row constant buffer clamp-load-select and sign-guard folding | not needed: D3D12 binds constants through root signatures, whose rows this leaves as they were, and a folded sign guard only saves instructions | not needed: D3D12 binds constants through root signatures, whose rows this leaves as they were, and a folded sign guard only saves instructions |
| [#720](https://github.com/jdrly/gw2-on-mac/issues/720) Mullion (D3D11): Add versionless D3D11 recipe recorder, keying fixes, and IMullionPrewarm replay | not needed: only D3D11 records recipes, and D3D12 has a pipeline replay of its own | not needed: only D3D11 records recipes, and D3D12 has a pipeline replay of its own |
| [#717](https://github.com/jdrly/gw2-on-mac/issues/717) Mullion (airconv): Replace per-attribute vertex pulling branches with branchless bounds checks | not needed: it only takes branches out, and every vertex reads what it read before | not needed: it only takes branches out, and every vertex reads what it read before |
| [#718](https://github.com/jdrly/gw2-on-mac/issues/718) Mullion (Metal 4): Narrow fragment-only render fence waits on Apple10+ GPUs | not needed: D3D12 encodes its passes and fences in its own command queue | not needed: D3D12 encodes its passes and fences in its own command queue |
| [#712](https://github.com/jdrly/gw2-on-mac/issues/712) Mullion: Specialize D3D11 pixel shaders with SM50_SHADER_FLAG_NO_ANISO_BIAS for unbiased samplers | not needed: D3D12 sets the flag for the whole device, and only D3D11 reads the new reflection | not needed: D3D12 sets the flag for the whole device, and only D3D11 reads the new reflection |
| [#707](https://github.com/jdrly/gw2-on-mac/issues/707) Mullion: Move ResourceInitializer offscreen upload queue onto native Metal 4 | not needed: D3D12 has no ResourceInitializer | not needed: D3D12 has no ResourceInitializer |
| [#705](https://github.com/jdrly/gw2-on-mac/issues/705) Mullion: Move D3D11 spatial MetalFX scaling onto native MTL4CommandQueue | not needed: D3D12 uses its own scaler path | not needed: D3D12 uses its own scaler path |
