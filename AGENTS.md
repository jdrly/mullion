# jdrly/mullion, branch swtor-arm64

This branch of my Mullion fork is for Star Wars: The Old Republic on Apple Silicon: Direct3D 12, and Direct3D 11 beside
it, on athei's Mach9 engine. AI agents write its changes, and they stay here.
[`docs/swtor-arm64/README.md`](docs/swtor-arm64/README.md) says what it builds and how it differs from `gw2-on-mac`,
which it started from. My decisions in [`docs/gw2/adr/`](docs/gw2/adr/README.md) hold here too.

- **Nothing goes to `dttdrv/mullion`, `3Shain/dxmt` or athei's repositories.** No issue, no pull request, no comment,
  no discussion, not even a finding. A finding upstream should hear about goes to me, and I decide.
- Every `gh` command names the fork: `--repo jdrly/mullion`, and `--base swtor-arm64` for `gh pr create`. Without them
  `gh` in a fork picks the upstream repository.
- Work branches off `swtor-arm64` and comes back through a pull request. `main` mirrors upstream, and `gw2-on-mac`,
  `swtor-on-mac` (the default branch) and `nw-on-mac` have their own rules. Leave all four alone from here.
- **Never merge `gw2-on-mac` into this branch.** Take single commits with `git cherry-pick -x`.
- A pull request runs `Lint` and `Host tests`, which are free. The Mac build costs money: start it only when I ask.
- Mark every AI-written commit as such in its body.
- Upstream's [`docs/CODE.md`](docs/CODE.md), [`docs/TESTING.md`](docs/TESTING.md) and
  [`docs/DEBUGGING.md`](docs/DEBUGGING.md) still say how the code and its tests are written. Upstream's
  [`CONTRIBUTING.md`](CONTRIBUTING.md) doesn't apply where it says to report something or where a change starts.
- In what I publish: first person, no em dashes.

## Shared code

`gw2-on-mac` has the same `src/mullion`, `src/winemetal`, `src/airconv` and `src/util`. Every pull request that touches
one of them says in its body what becomes of the change on the other branch, one of:

- `ported <sha>`
- `not needed: <reason>`
- `owed: <issue>`

For a commit of `gw2-on-mac`, [`docs/swtor-arm64/PORT-LEDGER.md`](docs/swtor-arm64/PORT-LEDGER.md) gets the same line.

## Hard rules

My reasons are in [ADR 0002](docs/gw2/adr/0002-no-gw2-switches.md).

1. **No `MULLION_*` switches beyond upstream's `f75e0684`.** CI fails a build that has one.
2. **Out with the old, in with the new.** A change deletes the path it replaces and is written in Mullion's own
   classes: no wrappers ported from DXMT, no second path beside the first.
