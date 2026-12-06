# CloudCaisson convenience targets. The build itself is CMake + Ninja (see CMakePresets.json).
#
#   make pov-benchmark                    # build release, run every PoV suite, write
#                                         # docs/benchmarks/pov-results.json + docs/BENCHMARKS.md
#   make pov-benchmark POV_PROFILE=quick  # smoke-sized run (about a minute)
#   make pov-report                       # re-render docs/BENCHMARKS.md from the results JSON
#   make pov-check                        # verify the report matches the results JSON
#
# Windows: LLVM-MinGW ships GNU make as `mingw32-make`; the targets are shell-agnostic.
# Without make: `python -m pov all` with python/ on PYTHONPATH does the same.

PYTHON      ?= python
POV_PROFILE ?= full
BUILD_DIR   ?= build-release

export PYTHONPATH := $(CURDIR)/python
export PYTHONDONTWRITEBYTECODE := 1
export PYTHONIOENCODING := utf-8

.PHONY: pov-benchmark pov-report pov-check

pov-benchmark:
	$(PYTHON) -m pov all --profile $(POV_PROFILE) --build-dir $(BUILD_DIR)

pov-report:
	$(PYTHON) -m pov report

pov-check:
	$(PYTHON) -m pov report --check
