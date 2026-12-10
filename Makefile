.DEFAULT_GOAL := help

PYTHON ?= python3
WEB_DIR ?= .build/web
UV ?= uv
QUALITY = $(UV) run --locked --only-group lint --python "$(PYTHON)"
PYTEST = $(UV) run --locked --only-group test --python "$(PYTHON)" python -m pytest
RELEASE = $(UV) run --locked --only-group release --python "$(PYTHON)"
C_SOURCES := $(wildcard native/*.c native/*.h native/*.inc include/*.h tools/*.c tools/*.h tests/*.c)
BUILD_FLAGS ?=

major_arg = $(if $(VERSION),--version "$(VERSION)")
cache_arg = $(if $(SOURCE_CACHE),--source-cache "$(SOURCE_CACHE)")

.PHONY: help native web extract check-patches test memcheck verify lint lint-style lint-python lint-python-style lint-c lint-c-format install-hooks format wheel sdist release-wheel npm-pack

help:
	@printf '%s\n' \
	  'make native      Build the native engines for Python' \
	  'make web         Build the WebAssembly engines and worker' \
	  'make extract     Export the C header, shared library, and LLVM bitcode' \
	  'make check-patches  Apply the patch series to each pinned release' \
	  'make test        Compare native plans with stock PostgreSQL' \
	  'make memcheck    Run native differential cases under Valgrind (Linux)' \
	  'make verify      Compare stock, native, and WebAssembly results' \
	  'make install-hooks  Enable local pre-commit lint and type checks' \
	  'make lint        Check Python and C (latest PostgreSQL headers, or VERSION=16)' \
	  'make format      Apply Ruff and clang-format to the project sources' \
	  'make wheel       Package all native engines in a local wheel' \
	  'make sdist       Package the standalone sources' \
	  'make release-wheel  Build and test the wheel for this platform' \
	  'make npm-pack    Package all built web engines from WEB_DIR into dist/' \
	  '' \
	  'Compare upstream dispatch targets: python tools/fmgr.py OLD/fmgrtab.c NEW/fmgrtab.c' \
	  'Builds and tests cover all majors by default. Example: make verify VERSION=16'

native extract check-patches:
	"$(PYTHON)" tools/build.py $@ $(major_arg) $(cache_arg)

web:
	"$(PYTHON)" tools/build.py web $(major_arg) $(cache_arg) --out "$(WEB_DIR)"

test: native
	$(PYTEST) tests $(if $(VERSION),--pg-version "$(VERSION)") $(if $(filter 1,$(LARGE)),--large)

memcheck: native
	$(PYTEST) tests $(if $(VERSION),--pg-version "$(VERSION)") --memcheck

verify: native web
	$(PYTEST) tests $(if $(VERSION),--pg-version "$(VERSION)") --web-dir "$(WEB_DIR)"

install-hooks:
	git config core.hooksPath .githooks
	@echo "Git hooks enabled. Bypass an individual commit with --no-verify."

lint: lint-python lint-c

lint-style: lint-python-style lint-c-format

lint-python: lint-python-style
	$(UV) run --locked --only-group dev --python "$(PYTHON)" mypy pgwhatif tests/test_api.py

lint-python-style:
	$(QUALITY) ruff check .
	$(QUALITY) ruff format --check .

lint-c-format:
	$(QUALITY) clang-format --dry-run --Werror $(C_SOURCES)

lint-c: lint-c-format
	$(QUALITY) python tools/build.py lint-c $(major_arg) $(cache_arg)

format:
	$(QUALITY) ruff check --fix .
	$(QUALITY) ruff format .
	$(QUALITY) clang-format -i $(C_SOURCES)

wheel sdist:
	$(RELEASE) python -m build --$@ $(BUILD_FLAGS)

release-wheel:
	@set -eu; scratch=$$(mktemp -d); trap 'rm -rf "$$scratch"' EXIT; \
	  $(RELEASE) python -m build --sdist $(BUILD_FLAGS) --outdir "$$scratch"; \
	  $(RELEASE) python -m cibuildwheel --config-file '{package}/cibuildwheel.toml' --output-dir dist "$$scratch"/*.tar.gz

npm-pack:
	"$(PYTHON)" scripts/pack_npm.py "$(WEB_DIR)" dist
