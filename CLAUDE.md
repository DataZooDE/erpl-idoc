# CLAUDE.md

Guidance for Claude Code when working in this repository.

## Project

`erpl_idoc` is a DuckDB extension for SAP IDocs: it reads, builds, validates and converts IDoc files
offline, and sends IDocs to SAP and monitors them through erpl's `erpl_rfc`. That dependency exists at
runtime only, as SQL macros in `src/idoc_macros.cpp`. One source tree builds on DuckDB v2.0.1 and v1.5.6.
Version differences are hidden behind `duckdb-compat`, so call sites contain no `#if`.

## Build and test

- `GEN=ninja make debug` (always with `GEN=ninja`; never two builds or test runs at the same time)
- `make sql_tests`, `make core_tests`, `make core_tests_format`
- `make examples`: every example prints `PASS` lines and checks itself.
- `make check_docs`: every ```sql block in README.md, docs/, the example READMEs and the plugin
  (`plugins/erpl-idoc`) runs. Every `sap_idoc_*` / `erpl_idoc_*` name, plugin skill and plugin command
  mentioned must exist, and the plugin's manifests and frontmatter are checked.
- `make validate_plugin`: `claude plugin validate`.
- `_live` variants need erpl_rfc and the a4h trial.
- `make bench`: release build, volume budgets.
- Before pushing a change to C++, syntax-check every changed file against DuckDB 2.0 as well.

## Claude Code plugin

`plugins/erpl-idoc/` is the user-facing Claude Code plugin; the marketplace manifest is
`.claude-plugin/marketplace.json`. It has:
- skills under `skills/erpl-idoc-*/SKILL.md`, organised by **user task**, not by function; long material
  goes in `references/`;
- slash commands under `commands/`, invoked as `/erpl-idoc:<name>`.

Rules:
- **A public API change updates the README/guides and the skill that covers it.**
  `make check_docs` fails on a name that no longer exists.
- **SQL in a skill must run.** It uses the fixture files of `scripts/doc_snippets/fixtures.sh`.
  - Blocks that need SAP go last on a page; they are detected and skipped offline.
  - Illustrative SQL with placeholders goes in ```text fences.
- **Other DataZoo plugins are named, never copied.** Give the skill name plus the install line, e.g. erpl's
  `erpl-setup` with `/plugin marketplace add DataZooDE/erpl` → `/plugin install erpl@erpl`.
- **At release, set `plugins/erpl-idoc/.claude-plugin/plugin.json` `version` to the tag date.**

## Commits

Conventional commits (`feat:`, `fix:`, `docs:` …), with no AI attribution. Work on a branch, open a PR,
and merge when CI is green.
