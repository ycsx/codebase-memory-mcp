# Upstream Sync Log

This ledger records deliberate integrations from the upstream project. A scheduled
workflow may update the candidate report, but it must not mark code as integrated.
An entry is added only after a reviewed cherry-pick, patch application, or merge.

## Source

- Repository: `https://github.com/DeusData/codebase-memory-mcp`
- Ref: `main`
- Configuration: `.github/upstream-sync.json`
- Machine-readable state: `docs/upstream-sync-state.json`
- Candidate report: `docs/upstream-sync/latest.md`

The fork and the configured upstream currently have unrelated Git histories. Do not
use a blind merge as the synchronization policy. The current target tree is the
behavioral baseline: review the candidate report and selectively port upstream
updates, optimizations, algorithms, or features while preserving every fork-owned
capability. A protected path is never an automatic replacement candidate, and an
unprotected path still requires compatibility review.

The November ports landed in `be8aa9799`. Windows x64 validation covered
full and incremental indexing, including Unicode paths. The two reviews give
the fixtures, test counts and platform limits.
[November 6 review](upstream-sync/2026-11-06-review.md) · [November 24 review](upstream-sync/2026-11-24-review.md)

The [December review](upstream-sync/2026-12-14-review.md) covers the index and query changes in
9ddf7d6c4 and Windows process and watcher changes in 92564d985. The ledger
distinguishes partial ports from fixes adopted in full.

## Entries

| UTC date | Upstream commit | Target commit | Status | Method | Scope | Checks | Review / notes |
| --- | --- | --- | --- | --- | --- | --- | --- |
| 2026-11-24 | `808100974cf89324bafdf03a3278fa83bd697ac1` | `be8aa9799453364e9d9f3bc4ac0e844e0341e31e` | partial | manual port | Java own-package type priority | Windows CLANG64 C suites, CLI smoke and CI lint | Retains fork-specific external receiver modeling |
| 2026-11-24 | `9a7d53b47b342e1ec0936a29a0780e6f11691c84` | `be8aa9799453364e9d9f3bc4ac0e844e0341e31e` | integrated | manual port | Ungrouped Cypher aggregates over empty input | Windows CLANG64 C suites, CLI smoke and CI lint | Adapted to the fork's RETURN executor |
| 2026-11-24 | `51fd445f663fefabada1cb84b500039ece157479` | `be8aa9799453364e9d9f3bc4ac0e844e0341e31e` | partial | manual port | C-family .inc classification | Windows CLANG64 C suites, CLI smoke and CI lint | Uses the fork's disk classifier |
| 2026-11-24 | `5a666f2fa3431a3389027a3428e37816f7208f77` | `be8aa9799453364e9d9f3bc4ac0e844e0341e31e` | integrated | manual port | Repo-relative search_code directory globs and empty-result hints | Windows CLANG64 C suites, CLI smoke and CI lint | Covers the PowerShell and grep backends |
| 2026-11-24 | `5c54201ef8ed8903ffdaf8f417308c9f679aa09c` | `be8aa9799453364e9d9f3bc4ac0e844e0341e31e` | integrated | manual port | Watcher cooldown after successful reindexing | Windows CLANG64 C suites, CLI smoke and CI lint | Preserves managed remotes and pending change baselines |
| 2026-11-24 | `cbf379472f2358c6d3ca26fa64d5969779ae07e8` | `be8aa9799453364e9d9f3bc4ac0e844e0341e31e` | integrated | manual port | Five-minute watcher cooldown cap and scheduling tests | Windows CLANG64 C suites, CLI smoke and CI lint | Watcher test API is enabled only in test builds |
| 2026-11-24 | `a031122a4dece52db1b8a41b3944ccab43acad19` | `be8aa9799453364e9d9f3bc4ac0e844e0341e31e` | integrated | manual port | Retrofit Java/Kotlin outbound HTTP_CALLS edges | Windows x64 full and incremental graph fixtures, CLANG64 C suites and CI lint | Adapted to the fork's route creation and deduplication |
| 2026-11-24 | `c8c4b6c7dbb0ff87d3183b443e8190a3d79f642d` | `be8aa9799453364e9d9f3bc4ac0e844e0341e31e` | integrated | manual port | Limit Retrofit detection to interface methods with verb paths | Windows x64 full and incremental graph fixtures, CLANG64 C suites and CI lint | JAX-RS resources and class controllers retain HANDLES |
| 2026-11-24 | `5830c55c509df33313acd163b4293c56b1e2908c` | `be8aa9799453364e9d9f3bc4ac0e844e0341e31e` | integrated | manual port | C-family string line splices under CRLF | Windows x64 full and incremental graph fixtures, CLANG64 C suites and CI lint | Preserves source offsets during extraction |
| 2026-11-24 | `8efb059fe8d40797eb91000439bda05802a99a1b` | `be8aa9799453364e9d9f3bc4ac0e844e0341e31e` | integrated | manual port | C/C++ cross-file LSP handling of CRLF splices | Windows x64 full and incremental graph fixtures, CLANG64 C suites and CI lint | Checked target method and strategy against the LF fixture |
| 2026-11-24 | `08a7a586a41587c62079a4c3482d5a6068523480` | `be8aa9799453364e9d9f3bc4ac0e844e0341e31e` | partial | manual port | Dotted TypeScript alias filenames from PR #2975 | Windows x64 full and incremental graph fixtures, CLANG64 C suites and CI lint | Resolves the alias against files in the fork's graph |
| 2026-11-24 | `1862935360e7625f2746f56146fb3be5ae87c449` | `be8aa9799453364e9d9f3bc4ac0e844e0341e31e` | partial | manual port | Local resolution for missing or external ES import targets | Windows x64 full and incremental graph fixtures, CLANG64 C suites and CI lint | Retains ExternalPackage nodes and dependency edges |
| 2026-11-24 | `f9158d9e6ac24164a91403bf7a4cec0c93137ab9` | `be8aa9799453364e9d9f3bc4ac0e844e0341e31e` | partial | manual port | Discover deploy configs, scripts and ordinary env directories | Windows x64 full and incremental graph fixtures, CLANG64 C suites and CI lint | Adapted discovery, package walks and ignore overrides |
| 2026-11-24 | `a21efacfdebf29c170b3845666c05eef7a5341e5` | `be8aa9799453364e9d9f3bc4ac0e844e0341e31e` | partial | manual port | Incremental discovery of changes under deploy/ | Windows x64 full and incremental graph fixtures, CLANG64 C suites and CI lint | Fork fixture checks added Helm configuration after sequential and parallel incremental indexing |
| 2026-12-15 | `041eb99c11692b93d43ea72c884cc50c51285db5` | `9ddf7d6c42879ab645f3a76599513c29d754557c` | partial | manual port | JAX-RS class and method paths | Windows x64 C suites, CI lint and index regressions | Keep endpoint ownership and Spring handling |
| 2026-12-15 | `bd640caa918d5819f82c692a20005cdf83689778` | `9ddf7d6c42879ab645f3a76599513c29d754557c` | integrated | manual port | Elixir channel detection | Windows x64 C suites, CI lint and index regressions | Exercise Phoenix broadcasts and subscriptions |
| 2026-12-15 | `92725a5eeac0345bc0c4cb52ed88a38a7103ab37` | `92564d985c734d8d74b8d02f0d18f007dd6da473` | integrated | manual port | Windows stdio process lifetime | Windows guards, two Codex clients and 92 C suites | Track the spawning client with a process handle |
| 2026-12-15 | `6166934defd9bc5b687ab9c8de3779e71a844395` | `9ddf7d6c42879ab645f3a76599513c29d754557c` | integrated | manual port | COUNT of unbound optional variables | Windows x64 C suites, CI lint and index regressions | Exclude missing entities and preserve COUNT(*) |
| 2026-12-15 | `452485f73e488c86e01c90b6cf3935971e723792` | `9ddf7d6c42879ab645f3a76599513c29d754557c` | integrated | manual port | JAX-RS relative templates | Windows x64 C suites, CI lint and index regressions | Support paths with and without a leading slash |
| 2026-12-15 | `f1e36b583d3a21664b373f854466c676897a5560` | `92564d985c734d8d74b8d02f0d18f007dd6da473` | partial | manual port | Windows Unicode watcher paths | Windows guards, two Codex clients and 92 C suites | Preserve roots on inconclusive errors and handle worker cleanup |
| 2026-12-15 | `71e1659deccd2ee2b9ed66b5c02dc9d591d16ffe` | `9ddf7d6c42879ab645f3a76599513c29d754557c` | integrated | manual port | Graph buffer allocation failure | Windows x64 C suites, CI lint and index regressions | Leave no unreachable edge on failure |
| 2026-12-15 | `1d9590cc12f5312d817c8a7516b08b1fe3ce64ae` | `9ddf7d6c42879ab645f3a76599513c29d754557c` | integrated | manual port | COBOL scanner termination | Windows x64 C suites, CI lint and index regressions | Exercise short files at end of input |
| 2026-12-15 | `81b441e0248508610669809db329fc9ac1847fb8` | `9ddf7d6c42879ab645f3a76599513c29d754557c` | partial | manual port | JS and TS bindings | Windows x64 C suites, CI lint and index regressions | Suppress weak name guesses for local bindings only |
| 2026-12-15 | `296f213468f0631d5edaac60b4ad2b20f5f5f9ea` | `9ddf7d6c42879ab645f3a76599513c29d754557c` | integrated | manual port | WITH aggregation | Windows x64 C suites, CI lint and index regressions | Share the missing-value rules with RETURN |
| 2026-12-15 | `3f7a6f8a842fd590487cafd19030e78a49f94999` | `9ddf7d6c42879ab645f3a76599513c29d754557c` | integrated | manual port | Invalid Cypher regular expressions | Windows x64 C suites, CI lint and index regressions | Return a query warning |
| 2026-12-15 | `8e0017d1510f515dfe4d57182b1cd86db4365664` | `9ddf7d6c42879ab645f3a76599513c29d754557c` | partial | manual port | FastAPI dependencies | Windows x64 C suites, CI lint and index regressions | Use the extraction batch available in each local pipeline |
| 2026-12-15 | `f17f2809e61173e890c5751be69fe3d6b6f0caf8` | `9ddf7d6c42879ab645f3a76599513c29d754557c` | partial | manual port | Duplicate CALLS edges | Windows x64 C suites, CI lint and index regressions | Choose the earliest valid site at equal confidence |
| 2026-12-15 | `164d79546319cfb0726ef03db1a5c5e440f90d37` | `9ddf7d6c42879ab645f3a76599513c29d754557c` | integrated | manual port | File node Git metadata | Windows x64 C suites, CI lint and index regressions | Merge change counts without losing existing properties |
| 2026-12-15 | `ff8f84e718f7f61d987ccc1222f096da72fe8587` | `9ddf7d6c42879ab645f3a76599513c29d754557c` | integrated | manual port | Search normalization | Windows x64 C suites, CI lint and index regressions | Recognize tabs in multi-word queries |
| 2026-12-15 | `51cbb38992f254ac2d9b11a02067a861427026c2` | `9ddf7d6c42879ab645f3a76599513c29d754557c` | integrated | manual port | Channel walker | Windows x64 C suites, CI lint and index regressions | Traverse siblings with a cursor |
| 2026-12-15 | `910544976d63c37bbc38f4232bc36d7f604a87f4` | `9ddf7d6c42879ab645f3a76599513c29d754557c` | integrated | manual port | TypeScript budget on Windows | Windows x64 C suites, CI lint and index regressions | Use a bounded 64-bit counter |
| 2026-12-15 | `b434b00b8f0de3249d0f866bf035ebcae157e139` | `9ddf7d6c42879ab645f3a76599513c29d754557c` | integrated | manual port | Type registry allocation | Windows x64 C suites, CI lint and index regressions | Keep the method index in the temporary arena |
| 2026-12-15 | `db7c2f28bcebb9a35d4732bfaf4f977088f9c74d` | `9ddf7d6c42879ab645f3a76599513c29d754557c` | integrated | manual port | Unterminated ignore character classes | Windows x64 C suites, CI lint and index regressions | Avoid matching malformed ignore patterns |
| 2026-12-15 | `aad1a5bf67a5d0be5f7dabbb882f16cb29afe75b` | `9ddf7d6c42879ab645f3a76599513c29d754557c` | partial | manual port | Cypher WHERE scalar functions | Windows x64 C suites, CI lint and index regressions | Use the fork's existing function evaluator |
| 2026-12-15 | `a736fb11dabc9b454ca9dee0a49288b53b137356` | `9ddf7d6c42879ab645f3a76599513c29d754557c` | integrated | manual port | Qualified suffix matching | Windows x64 C suites, CI lint and index regressions | Accept C++ scope separators |
| 2026-12-15 | `6eb6dc28ec43b5d13c58b3d3f69ce34501632643` | `9ddf7d6c42879ab645f3a76599513c29d754557c` | partial | manual port | Go net/http caller detection | Windows x64 C suites, CI lint and index regressions | Resolve imported aliases and default client methods |
| 2026-12-15 | `62c3002e25cd04c6410d226f5e7a81f3c1cf0368` | `9ddf7d6c42879ab645f3a76599513c29d754557c` | integrated | manual port | Go request path literals | Windows x64 C suites, CI lint and index regressions | Include relative paths |
| 2026-12-15 | `573bdb32ee4566e0e86fd891a27675a4d848b82e` | `9ddf7d6c42879ab645f3a76599513c29d754557c` | partial | manual port | Java nested interfaces | Windows x64 C suites, CI lint and index regressions | Resolve using package and declaring type in both pipelines |
| 2026-12-15 | `0a55edeb103a182f5ad1acb71da4cdf4954fd975` | `9ddf7d6c42879ab645f3a76599513c29d754557c` | partial | manual port | Java base resolution | Windows x64 C suites, CI lint and index regressions | Use one shared resolver in the local pipeline |
