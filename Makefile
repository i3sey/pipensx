.DEFAULT_GOAL := help

CMAKE_BIN ?= cmake
PIPENSX_METADATA_INDEX ?= $(CURDIR)/resources/catalog/game_metadata_index.json
MTP_DIR ?=
NRO_SRC ?= $(CURDIR)/build-switch/pipensx.nro
PIPENSX_DAEMON_HEAP_MB ?= 32
DEPLOY_CLEAN ?= 0
DOCKER_SWITCH_IMAGE ?= devkitpro/devkita64:zstd

.PHONY: help pc test switch switch-docker compdb hooks probe daemon clean audit deploy bot-deploy bot-run

help:
	@echo "pipensx build targets:"
	@echo "  make pc            Build the portable command-line client"
	@echo "  make test          Build and run the PC test suite"
	@echo "  make switch        Build build-switch/pipensx.nro (host devkitPro)"
	@echo "  make switch-docker Build build-switch/pipensx.nro inside Docker ($(DOCKER_SWITCH_IMAGE))"
	@echo "  make compdb        Regenerate build-pc/compile_commands.json via bear"
	@echo "  make hooks         Enable repo git hooks (.githooks/pre-commit)"
	@echo "  make probe         Build the sysmodule probe (src/probe/README.md)"
	@echo "  make daemon        Build the pipensx daemon sysmodule (src/daemon/)"
	@echo "  make audit         Scan the complete Git history with gitleaks"
	@echo "  make deploy MTP_DIR='mtp://...' [DEPLOY_CLEAN=1]"
	@echo "  make bot-deploy    Upload build-switch/pipensx.nro to Switch via sys-autopilot-plus"
	@echo "  make bot-run       Build, upload, and launch pipensx via sys-autopilot-plus"
	@echo "  make clean         Remove PC and Switch build outputs"

pc:
	$(MAKE) -f Makefile.pc

test:
	$(MAKE) -f Makefile.pc test

switch:
	CMAKE_BIN="$(CMAKE_BIN)" \
	PIPENSX_METADATA_INDEX="$(PIPENSX_METADATA_INDEX)" \
	PIPENSX_BUNDLE_CATALOG="$(PIPENSX_BUNDLE_CATALOG)" \
	PIPENSX_ENABLE_TEST_API="$(PIPENSX_ENABLE_TEST_API)" \
	$(MAKE) -f Makefile.switch

switch-docker:
	docker run --rm --pull=never --user "$$(id -u):$$(id -g)" \
		-e DEVKITPRO=/opt/devkitpro \
		-e PIPENSX_ENABLE_TEST_API="$(PIPENSX_ENABLE_TEST_API)" \
		-v "$(CURDIR):$(CURDIR)" -w "$(CURDIR)" \
		$(DOCKER_SWITCH_IMAGE) make switch

compdb:
	@command -v bear >/dev/null || { \
		echo "bear is required to generate build-pc/compile_commands.json" >&2; \
		exit 2; \
	}
	$(MAKE) -f Makefile.pc clean
	mkdir -p build-pc
	bear --output build-pc/compile_commands.json -- $(MAKE) -f Makefile.pc test

hooks:
	git config core.hooksPath .githooks
	@echo "Enabled git hooks path: .githooks"

# Kept out of `make switch`: the probe is an investigation artifact, not part of
# the app's release path.
probe: switch
	$(CMAKE_BIN) --build build-switch --target pipensx_probe_nsp --parallel
	$(CMAKE_BIN) --build build-switch --target pipensx_probe_client_nro --parallel
	@echo "Probe SD layout: $(CURDIR)/build-switch/probe/"

# Also out of `make switch`: until the daemon has proven itself, it ships
# separately and is started by hand from ovlSysmodules.
# PIPENSX_DAEMON_HEAP_MB=64 make daemon  to re-measure the memory ceiling.
daemon: switch
	$(CMAKE_BIN) -S . -B build-switch \
		-DPIPENSX_DAEMON_HEAP_MB=$(PIPENSX_DAEMON_HEAP_MB) >/dev/null
	$(CMAKE_BIN) --build build-switch --target pipensx_daemon_nsp --parallel
	@echo "Daemon SD layout: $(CURDIR)/build-switch/daemon/"

audit:
	@command -v gitleaks >/dev/null || { \
		echo "gitleaks is required: https://github.com/gitleaks/gitleaks" >&2; \
		exit 2; \
	}
	gitleaks git . --redact --no-banner

deploy:
	MTP_DIR="$(MTP_DIR)" NRO_SRC="$(NRO_SRC)" \
	DEPLOY_CLEAN="$(DEPLOY_CLEAN)" scripts/deploy_switch.sh

bot-deploy: switch
	python3 .agents/skills/switch-autopilot/scripts/switch_autopilot.py upload "$(NRO_SRC)"

bot-run: bot-deploy
	python3 .agents/skills/switch-autopilot/scripts/switch_autopilot.py launch-pipensx

clean:
	$(MAKE) -f Makefile.pc clean
	$(MAKE) -f Makefile.switch clean
