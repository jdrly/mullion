# jdrly/mullion, branch gw2-on-mac

This branch of my Mullion fork is for Guild Wars 2 on Apple Silicon (`jdrly/gw2-on-mac`): Direct3D 11 on athei's Mach9
engine. AI agents write its changes, and they stay here. [`docs/gw2/README.md`](docs/gw2/README.md) says what it builds
and how it differs from upstream, [`docs/gw2/adr/`](docs/gw2/adr/README.md) holds my decisions.

- **Nothing goes to `dttdrv/mullion`, `3Shain/dxmt` or athei's repositories.** No issue, no pull request, no comment,
  no discussion, not even a finding. A finding upstream should hear about goes to me, and I decide.
- Every `gh` command names the fork: `--repo jdrly/mullion`, and `--base gw2-on-mac` for `gh pr create`. Without them
  `gh` in a fork picks the upstream repository.
- Work branches off `gw2-on-mac` and comes back through a pull request. `main` mirrors upstream, and `swtor-on-mac`
  (the default branch), `swtor-arm64` and `nw-on-mac` have their own rules. Leave all four alone from here.
- A pull request that touches `src/mullion`, `src/winemetal`, `src/airconv` or `src/util` adds a row to
  [`docs/gw2/PORT-LEDGER.md`](docs/gw2/PORT-LEDGER.md): for `swtor-arm64` and `nw-on-mac` each, `ported <sha>`,
  `not needed: <reason>` or `owed: <issue>`. A port is `git cherry-pick -x`, and the first port of an upstream fix wins.
- Pull requests and pushes run only the free Linux jobs, `Lint` and `Host tests`. The build is a paid Mac, for a build I
  release or pin: `gh workflow run gw2.yml --repo jdrly/mullion --ref gw2-on-mac -f publish=true`. Start it only when I
  ask, and never add another trigger to it. A pinned commit goes into `.github/gw2/protected-pins.txt`.
- Day to day the driver is built on my M5 Max ([how](docs/gw2/README.md#building-it-yourself)), only when I have said an
  agent may and never while a game or Wine runs.
- Mark every AI-written commit as such in its body.
- Upstream's [`docs/CODE.md`](docs/CODE.md), [`docs/TESTING.md`](docs/TESTING.md) and
  [`docs/DEBUGGING.md`](docs/DEBUGGING.md) still say how the code and its tests are written. Upstream's
  [`CONTRIBUTING.md`](CONTRIBUTING.md) doesn't apply where it says to report something or where a change starts.
- In what I publish: first person, no em dashes.

## Hard rules

My reasons are in [ADR 0002](docs/gw2/adr/0002-no-gw2-switches.md).

1. **No `MULLION_*` switches beyond upstream's `f75e0684`.** `Lint` fails on one named by a whole string in `src/`.
   Review has to catch a name put together at run time.
2. **Out with the old, in with the new.** A change deletes the path it replaces and is written in Mullion's own
   classes: no wrappers ported from DXMT, no second path beside the first.
