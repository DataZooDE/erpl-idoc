PROJ_DIR := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))

# Configuration of extension
EXT_NAME=erpl_idoc
EXT_CONFIG=${PROJ_DIR}extension_config.cmake

# vcpkg provides dependencies (tinyxml2). Same wiring as erpl-web.
VCPKG_TOOLCHAIN_PATH?=${VCPKG_ROOT}/scripts/buildsystems/vcpkg.cmake

# Include the Makefile from extension-ci-tools
include extension-ci-tools/makefiles/duckdb_extension.Makefile

# ---------------------------------------------------------------------------
# Convenience targets
# ---------------------------------------------------------------------------

# Run every SQL test one-by-one against the debug unittest binary (the runner
# only accepts a single test path per invocation). These tests are offline;
# the live-SAP tests are the test/e2e/m*.sh scripts (`make e2e`).
UNITTEST=build/debug/test/unittest
.PHONY: sql_tests
sql_tests: debug
	@for t in test/sql/*.test; do echo "== $$t =="; $(UNITTEST) --test-dir . "$$t" || exit 1; done

# Fast, DuckDB-free unit tests for the pure format core (compiled standalone with
# the bundled Catch2 — seconds, no full extension build needed).
# Fast, DuckDB-free unit tests for the pure format core (Catch2). tinyxml2 comes from
# the vcpkg_installed tree that `make debug`/`make release` populate, so run a build
# first. VCPKG_INSTALLED can be overridden to point at another install prefix.
# Derive the vcpkg triplet prefix from wherever tinyxml2.h landed (skips the
# vcpkg_installed/vcpkg metadata dir and is triplet-agnostic).
VCPKG_TXML_H := $(firstword $(wildcard build/debug/vcpkg_installed/*/include/tinyxml2.h) $(wildcard build/release/vcpkg_installed/*/include/tinyxml2.h))
VCPKG_PREFIX := $(patsubst %/include/tinyxml2.h,%,$(VCPKG_TXML_H))
# Format-core tests only — no tinyxml2, no vcpkg (just the bundled Catch2). Suitable
# for a fast CI job that has the duckdb submodule but no vcpkg install.
.PHONY: core_tests_format
core_tests_format:
	mkdir -p build
	g++ -std=c++17 -O0 -g -Isrc/include -Isrc/idoc -Iduckdb/third_party/catch \
	    test/cpp/test_main.cpp test/cpp/test_idoc_format.cpp test/cpp/test_idoc_stream.cpp test/cpp/test_idoc_split.cpp test/cpp/test_idoc_sap_options.cpp \
	    src/idoc/idoc_format.cpp \
	    -o build/core_tests_format
	IDOC_FIXTURE=test/fixtures/flight.idoc build/core_tests_format

# Full core tests incl. the IDoc-XML core (tinyxml2 from the vcpkg_installed tree that
# `make debug`/`make release` populate — run a build first).
.PHONY: core_tests
core_tests:
	g++ -std=c++17 -O0 -g -Isrc/include -Isrc/idoc -I$(VCPKG_PREFIX)/include -Iduckdb/third_party/catch \
	    test/cpp/test_main.cpp test/cpp/test_idoc_format.cpp test/cpp/test_idoc_stream.cpp test/cpp/test_idoc_split.cpp test/cpp/test_idoc_sap_options.cpp test/cpp/test_idoc_xml.cpp test/cpp/test_idoc_xml_stream.cpp \
	    src/idoc/idoc_format.cpp src/idoc/idoc_xml.cpp \
	    -L$(VCPKG_PREFIX)/lib -ltinyxml2 \
	    -o build/core_tests
	IDOC_FIXTURE=test/fixtures/flight.idoc build/core_tests

# Live end-to-end tests against the real A4H trial (require erpl_rfc + a reachable
# SAP system). Each script self-skips if its prerequisites are missing.
.PHONY: e2e
e2e: debug
	@for s in test/e2e/m*.sh; do echo "== $$s =="; bash "$$s" || exit 1; done

# Documentation that runs: every example checks itself (PASS lines; the first FAIL stops it),
# every ```sql block in README.md, docs/ and the example READMEs runs against the build, and
# every sap_idoc_* name they mention must exist. Offline by default; the _live variants also
# need erpl_rfc and the a4h trial (they set up and remove the flight they book on).
.PHONY: examples examples_live check_docs check_docs_live check_links
examples: debug
	scripts/run_examples.sh

examples_live: debug
	rm -f examples/live/out_job_state.duckdb   # a fresh job: no unit IDs or watermark from an earlier run
	bash test/e2e/setup_a4h_idoc.sh >/dev/null
	scripts/run_examples.sh --live; rc=$$?; bash test/e2e/setup_a4h_idoc.sh --teardown >/dev/null; exit $$rc

check_docs: debug check_links
	python3 scripts/check_doc_snippets.py

# Every relative link and #anchor in the tracked markdown resolves (offline, no build needed).
check_links:
	python3 scripts/check_md_links.py

# The Claude Code plugin's manifests, as Claude Code itself reads them (needs the claude CLI);
# check_docs covers the names, the SQL and the frontmatter of the skills and commands.
# What telemetry sends, against a loopback recorder (release build, offline).
.PHONY: test_telemetry
test_telemetry:
	scripts/test_telemetry.sh

.PHONY: validate_plugin
validate_plugin:
	claude plugin validate .
	claude plugin validate plugins/erpl-idoc

check_docs_live: debug
	bash test/e2e/setup_a4h_idoc.sh >/dev/null
	# SAP's NW RFC library never frees its metadata cache; LeakSanitizer would fail every page that calls SAP.
	ASAN_OPTIONS="$${ASAN_OPTIONS:-}:detect_leaks=0" python3 scripts/check_doc_snippets.py --live; rc=$$?; bash test/e2e/setup_a4h_idoc.sh --teardown >/dev/null; exit $$rc

# The Definition of Done for the IDoc send/receive issues: one realistic integration
# run per backend x unit type. Needs test/e2e/setup_a4h_idoc.sh run once on a4h.
.PHONY: e2e_dod
e2e_dod: debug
	@for b in nwrfc proto; do for u in trfc bgrfc; do \
		echo "== DoD backend=$$b unit=$$u =="; ERPL_RFC_BACKEND=$$b UNIT=$$u bash test/e2e/m20_golden_flightbooking.sh || exit 1; \
	done; done

# Mass-produce a corpus of standard IDoc types from the live A4H system (via erpl-adt)
# for performance/compatibility testing. Choose the output format with FORMAT and the
# volume with REPEAT, e.g.:
#   make corpus                          # flat IDocs of the default standard types
#   make corpus FORMAT=xml               # IDoc-XML instead
#   make corpus FORMAT=both REPEAT=1000  # both, plus large multi-IDoc volume files
.PHONY: corpus
corpus: debug
	@FORMAT=$(or $(FORMAT),flat) REPEAT=$(or $(REPEAT),1) MIXED=$(or $(MIXED),0) \
		bash scripts/gen_idoc_corpus.sh $(or $(OUT_DIR),corpus)
# --- bench: realistic scenarios at volume, release build only (bench/README.md) ---------------
.PHONY: bench_data bench
bench_data:
	python3 bench/gen_s1.py $(BENCH_S1) && python3 bench/gen_s2.py $(BENCH_S2) && python3 bench/gen_s3.py $(BENCH_S3)

bench:
	python3 bench/run.py $(SCEN) $(STEP)
