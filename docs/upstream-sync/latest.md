# Upstream Sync Candidate

The [December review](2026-12-14-review.md) covers the index and query changes in
9ddf7d6c4 and Windows process and watcher changes in 92564d985. The ledger
distinguishes partial ports from fixes adopted in full.

- Checked at: `2026-12-15T06:16:09Z`
- Source: `https://github.com/DeusData/codebase-memory-mcp.git` (`main`)
- Upstream commit: `6e4a1b2635c35af2c0cf4ec674bd6ba97d0f46f7`
- Target commit: `92564d985c734d8d74b8d02f0d18f007dd6da473`
- History relation: `unrelated`
- Merge base: `none`
- Target-only commits: `55`
- Source-only commits: `6335`
- Last integrated upstream commit: `62c3002e25cd04c6410d226f5e7a81f3c1cf0368`
- Sync policy: `selective-transplant`

> This is a review report. No upstream source code was merged by the audit. The local feature set remains the baseline.

## Source commits

- `381d3e4a05c91d38586f527ee05e3b9b710e6cd9` 2026-12-12	Merge origin/main into fix/issue-1409-java-record-patterns
- `3516b226ef0f1d5a3a0853478dfd0bbb827c0096` 2026-12-12	fix(mcp): class Ruby, C# and proven scope answers as language_rule
- `f3262de03dbc062ae0970e03982b132266fe49d3` 2026-12-12	fix(ts): keep return-type inference out of the expression memo
- `392cb9342814e52ca44d03b39102c9dc83bcbd27` 2026-12-12	fix(ts): resolve methods of an imported generic type
- `8854835dd5d0bddb34e70a7e98fced0646c5b8a0` 2026-12-12	fix(ts): bind a call of an imported name to the import
- `f61452707f15e2f13382474aefb59d0cc183592f` 2026-12-12	fix(ts): attribute calls in a nested function to that function
- `24e239badc6aa738d86e19459890e47ef7605af5` 2026-12-12	fix(ts): attribute calls in an object literal's methods to those methods
- `be51fc77e76fa932bd64648e39cc7c44a3029072` 2026-12-12	fix(ts): a name destructured from a typed receiver calls the member method
- `59ff020b9dc0b21c3006482ec7247d179b1b5de2` 2026-12-12	fix(ts): fields of a type from another file carry their declared types
- `7112a9de9fa79ffaa619e137483cecf9e9de5b15` 2026-12-12	fix(rust): resolve calls inside vec![..]
- `0a55edeb103a182f5ad1acb71da4cdf4954fd975` 2026-12-13	fix(pipeline): restore Java base resolver declarations after main merge
- `d68f0be5775658fd1d88c818335c6170bdccc7f6` 2026-12-13	fix(cli): pass windowsHide to spawned Node client adapters
- `e1b7dcb95b76f1a25631f0a0b8b644d3cdfda539` 2026-12-13	install: identify candidate verification failures
- `9d0cb849d205c707c14396f401e0281a4de2a08d` 2026-12-13	Merge pull request #3329 from DeusData/fix/release-retry-report-only
- `20e0f340bafe57db05da9ad479e5afefdecc19f8` 2026-12-13	Merge pull request #3343 from DeusData/fix/json-escape-node-props
- `3529dc5cde21a77d31a09a6efd4748f67d985d30` 2026-12-13	Merge pull request #3322 from GDemay/fix/daemon-refused-root-log-once
- `80d4a5c4b0edaf30994aaf300e76a8559c3c9e1c` 2026-12-13	Merge pull request #3325 from GDemay/fix/project-health-count-errors
- `239eb50c2012f370d5be566846a39b69f058f804` 2026-12-13	Merge pull request #3085 from GFN-CIS/gfn/hook-no-self-hash
- `84e0ca448b492f89c273609aa8669bdf9598a8ba` 2026-12-13	Merge pull request #3326 from GDemay/fix/php-same-namespace-defs
- `3b0923a06c39ff4fd020f5baadf77ad1de3f62d9` 2026-12-13	Merge pull request #3324 from ChrisRoyse/fix/groovy-doc-comments
- `e0e6e8346bb7487f0a18723a10eb837a82ac34f4` 2026-12-13	Merge pull request #3332 from DavidHLP/fix/issue-1409-java-record-patterns
- `2f8bb9958a03abb4bd5debd2b0008bfaa0c36fc8` 2026-12-13	Merge pull request #3336 from DeusData/feat/rust-verified-imports
- `9d9964311e70192c5898cc3b6c32e4fd94e49495` 2026-12-13	Merge pull request #3346 from DeusData/fix/trace-evidence-language-rule
- `66491e1596cd56575f2691f09287bfb2789c19ba` 2026-12-13	Merge origin/main into fix/issue-1233-java-nested-imports
- `bd1bcab4690452a27fcedadc03075641955689bd` 2026-12-13	Merge pull request #3362 from Charlie284/fix/install-candidate-verification
- `13be8491ce2bde98a220dedb6b9869857a98c2bf` 2026-12-13	pipeline: fill the Rust project-name set before publishing it
- `75d13473dc57b4f21cac35fb5b0595b14883494f` 2026-12-13	Merge origin/main into fix-2924-qualified-callee-past-cap
- `cc5dcaed39b563e4ed157c25bcb10f754bec96a3` 2026-12-13	Merge pull request #3360 from GDemay/fix/opencode-plugin-windowshide
- `d40bc6caedc9b03dd1e51d010b58bbafe7ba3c46` 2026-12-13	ci: fail fast when a runner image ships an empty ubuntu.sources
- `d9fdbcf60065d47b937e49c3e3cafa838a8cb506` 2026-12-13	Merge origin/main into fix/install-refresh-stale-skill
- `c7634c8311eb3a747816611b08ac056e028bd12c` 2026-12-13	Merge origin/main into fix/3062-hook-augment-rank
- `e6cbe407ba85ec01c8f19b417f240e039e0cb03e` 2026-12-14	Merge pull request #3197 from x-labb/fix-2924-qualified-callee-past-cap
- `0158238d313e0b7ac3783e965f3a5dbf9dbbe219` 2026-12-14	Merge origin/main into fix/issue-1233-java-nested-imports
- `b85d7f623f7a85d3c80e78db28ebe868d161a1c7` 2026-12-14	Merge pull request #3160 from zbrvvk/fix/3062-hook-augment-rank
- `0207f32838e9d91f96baac5381bb0f48845f0d44` 2026-12-14	Merge pull request #3349 from ChrisRoyse/fix/ts-return-memo
- `f8065f6ea5c6573fdeba4e8fa9951353d1b97411` 2026-12-14	Merge pull request #3350 from ChrisRoyse/fix/ts-imported-generic
- `f273e137b6e35593777474776275877c51525727` 2026-12-14	Merge pull request #3352 from ChrisRoyse/fix/ts-destructured-members
- `5c116d1779f835a672319d80773b03db23fe9de7` 2026-12-14	Merge origin/main into fix/ts-nested-callers
- `9da28f7e7e21378cbb63c337fa5b95e90921d8e9` 2026-12-14	Merge origin/main into fix/ts-crossfile-fields
- `08be90483d20fd3c4896b73b9acd7090cf1cf50f` 2026-12-14	pipeline: align the field-owner comment (clang-format)
- `4bf2bcfe576d213d02d44d4be8b60d1e4d6fcc7f` 2026-12-14	Merge pull request #3333 from DavidHLP/fix/issue-1233-java-nested-imports
- `bac88afd820c120931a59106c85de74ff0c9b2f8` 2026-12-14	Merge pull request #3306 from DeusData/fix/release-retry-memwaste-infra
- `0d931f7a126f4be93d153d639da33f69c3be97cb` 2026-12-14	Merge pull request #3317 from GDemay/fix/install-refresh-stale-skill
- `0f7154538fda611d451a8fe41544db97ee3155cb` 2026-12-14	Merge origin/main into ci/ubuntu-diag-macos-intel
- `d8edcb094c3c6feccd6b675c682200a0b3ee0744` 2026-12-14	ci: install ccache on ARM64 macOS only; drop the unused Microsoft apt feed
- `00425c33f1d0d2052fbead2f960a41bdcfe60799` 2026-12-14	Merge origin/main into fix/rust-vec-macro
- `ee3c2ece7bd44dd08479c14a985f1e6b0d464892` 2026-12-14	Merge pull request #3353 from ChrisRoyse/fix/ts-crossfile-fields
- `5ad4e4a8a40d1f1c20ecd1ad9129d4db2ae6c8d8` 2026-12-14	Merge pull request #3351 from ChrisRoyse/fix/ts-nested-callers
- `1c23853d2a5f2db5668956d86a34eac0512822e7` 2026-12-14	Merge pull request #3354 from ChrisRoyse/fix/rust-vec-macro
- `6e4a1b2635c35af2c0cf4ec674bd6ba97d0f46f7` 2026-12-14	Merge pull request #3339 from DavidHLP/ci/ubuntu-diag-macos-intel

## Tree differences

- `A	.claude-plugin/marketplace.json`
- `A	.codebase-memory.json`
- `D	.env.example`
- `M	.gitattributes`
- `M	.github/CODEOWNERS`
- `M	.github/ISSUE_TEMPLATE/config.yml`
- `A	.github/codeql/codeql-config.yml`
- `M	.github/dependabot.yml`
- `M	.github/label-actions.yml`
- `A	.github/pr-acknowledgement.md`
- `A	.github/scancode-constraints.txt`
- `D	.github/upstream-sync.json`
- `M	.github/workflows/_build.yml`
- `M	.github/workflows/_lint.yml`
- `A	.github/workflows/_memwaste.yml`
- `M	.github/workflows/_security.yml`
- `M	.github/workflows/_smoke.yml`
- `M	.github/workflows/_soak.yml`
- `M	.github/workflows/_test.yml`
- `M	.github/workflows/bug-repro.yml`
- `A	.github/workflows/cache-warm.yml`
- `M	.github/workflows/codeql.yml`
- `M	.github/workflows/dco.yml`
- `M	.github/workflows/dry-run.yml`
- `M	.github/workflows/fast-repro.yml`
- `A	.github/workflows/freebsd.yml`
- `M	.github/workflows/issue-labeler.yml`
- `M	.github/workflows/nightly-soak.yml`
- `M	.github/workflows/pages.yml`
- `A	.github/workflows/pr-acknowledgement.yml`
- `M	.github/workflows/pr.yml`
- `A	.github/workflows/release-retry.yml`
- `M	.github/workflows/release.yml`
- `M	.github/workflows/scorecard.yml`
- `M	.github/workflows/smoke.yml`
- `D	.github/workflows/soak.yml`
- `M	.github/workflows/stale.yml`
- `A	.github/workflows/test-impact-artifact.yml`
- `D	.github/workflows/upstream-sync.yml`
- `M	.gitignore`
- `M	CODE_OF_CONDUCT.md`
- `M	CONTRIBUTING.md`
- `T	Formula`
- `D	INSTALL.md`
- `M	MAINTAINERS.md`
- `M	Makefile.cbm`
- `M	README.md`
- `M	SECURITY.md`
- `M	THIRD_PARTY.md`
- `D	deploy/install-server.sh`

## Protected paths touched

- None detected.

## Candidate upstream paths

- `A	.claude-plugin/marketplace.json`
- `A	.codebase-memory.json`
- `D	.env.example`
- `M	.gitattributes`
- `M	.github/CODEOWNERS`
- `M	.github/ISSUE_TEMPLATE/config.yml`
- `A	.github/codeql/codeql-config.yml`
- `M	.github/dependabot.yml`
- `M	.github/label-actions.yml`
- `A	.github/pr-acknowledgement.md`
- `A	.github/scancode-constraints.txt`
- `D	.github/upstream-sync.json`
- `M	.github/workflows/_build.yml`
- `M	.github/workflows/_lint.yml`
- `A	.github/workflows/_memwaste.yml`
- `M	.github/workflows/_security.yml`
- `M	.github/workflows/_smoke.yml`
- `M	.github/workflows/_soak.yml`
- `M	.github/workflows/_test.yml`
- `M	.github/workflows/bug-repro.yml`
- `A	.github/workflows/cache-warm.yml`
- `M	.github/workflows/codeql.yml`
- `M	.github/workflows/dco.yml`
- `M	.github/workflows/dry-run.yml`
- `M	.github/workflows/fast-repro.yml`
- `A	.github/workflows/freebsd.yml`
- `M	.github/workflows/issue-labeler.yml`
- `M	.github/workflows/nightly-soak.yml`
- `M	.github/workflows/pages.yml`
- `A	.github/workflows/pr-acknowledgement.yml`
- `M	.github/workflows/pr.yml`
- `A	.github/workflows/release-retry.yml`
- `M	.github/workflows/release.yml`
- `M	.github/workflows/scorecard.yml`
- `M	.github/workflows/smoke.yml`
- `D	.github/workflows/soak.yml`
- `M	.github/workflows/stale.yml`
- `A	.github/workflows/test-impact-artifact.yml`
- `D	.github/workflows/upstream-sync.yml`
- `M	.gitignore`
- `M	CODE_OF_CONDUCT.md`
- `M	CONTRIBUTING.md`
- `T	Formula`
- `D	INSTALL.md`
- `M	MAINTAINERS.md`
- `M	Makefile.cbm`
- `M	README.md`
- `M	SECURITY.md`
- `M	THIRD_PARTY.md`
- `D	deploy/install-server.sh`

## Next step

Treat the current target tree as authoritative for existing behavior. Review the listed commits and paths, port only compatible upstream algorithms or features, preserve all local features, run the relevant checks, then use `scripts/upstream_sync.py record` with full source and target SHAs.
