# ============================================================
#  Kairos — Makefile (semplificato)
# ============================================================

PYTHON      := ./venv/bin/python
PYINSTALLER := $(abspath ./venv/bin/pyinstaller)

SRC_DIR     := src
VM_DIR      := $(SRC_DIR)/vm
LIBVM       := build/libvm.so
LIBVM_DAP   := build/libvm_dap.so
DIST_DIR    := build/dist
VM_SOURCES  := $(VM_DIR)/Janus.c $(VM_DIR)/Janus_dap.c
VM_HDRS     := $(wildcard $(VM_DIR)/*.h)

# Toolchain: solo gcc (nessun icx/clang nel default)
CC          := gcc
CXX         := g++
CFLAGS      := -shared -fPIC -Wall -Wextra -pthread
# `build` (standard): compilazione portabile, -O2, niente -march=native/-flto. Adatta per dev.
CFLAGS_BLD  := $(CFLAGS) -O2 -DNDEBUG -Wno-stringop-truncation
# `release`: massima ottimizzazione. MARCH=-march=native di default; i pacchetti
# Linux passano MARCH=-march=x86-64 (o vuoto su altre architetture) perche' il
# .so gira su CPU diverse da quella che lo compila.
MARCH       ?= -march=native
CFLAGS_REL  := $(CFLAGS) -O3 $(MARCH) -flto -fomit-frame-pointer -funroll-loops \
               -DNDEBUG -Wno-stringop-truncation
CFLAGS_DAP  := $(CFLAGS) -g -DDEBUG -DDAP_MODE
LDFLAGS_REL  := -Wl,-O1
VERSCRIPT   := $(VM_DIR)/libvm.map

RED    := \033[0;31m
GREEN  := \033[0;32m
YELLOW := \033[1;33m
CYAN   := \033[0;36m
RESET  := \033[0m

.PHONY: all build build-release build-dap test-dap run test test-error release release-app install-deps check-system check-deps check-pyinstaller clean help

# Default: release (massima ottimizzazione).
all: release

# `release`: libvm.so massima ottimizzazione (-O3 -march=native -flto). Default per `all`.
release: $(LIBVM)

# Compat: build-release ≡ release (legacy).
build-release: release

$(LIBVM): $(VM_SOURCES) $(VM_HDRS) $(VERSCRIPT) | check-deps
	@mkdir -p build
	@echo "$(CYAN)Release ($(CC) -O3 $(MARCH) -flto)...$(RESET)"
	$(CC) $(CFLAGS_REL) \
	    -Wl,--version-script=$(VERSCRIPT) \
	    $(LDFLAGS_REL) \
	    -o $(LIBVM) $(VM_SOURCES) -I$(VM_DIR)
	@echo "$(GREEN)Release OK$(RESET)"

# `build`: compilazione standard portabile (-O2, niente -march=native/-flto).
build: $(VM_SOURCES) $(VM_HDRS) $(VERSCRIPT) | check-deps
	@mkdir -p build
	@echo "$(CYAN)Build ($(CC) -O2)...$(RESET)"
	$(CC) $(CFLAGS_BLD) \
	    -Wl,--version-script=$(VERSCRIPT) \
	    -o $(LIBVM) $(VM_SOURCES) -I$(VM_DIR)
	@echo "$(GREEN)Build OK$(RESET)"

build-dap: check-deps
	@mkdir -p build
	@echo "$(CYAN)Build DAP ($(CC))...$(RESET)"
	$(CC) $(CFLAGS_DAP) -o $(LIBVM_DAP) $(VM_SOURCES) -I$(VM_DIR)
	@echo "$(GREEN)Build DAP OK: $(LIBVM_DAP)$(RESET)"

# Test C: pipe DAP + continue lungo (tests/fixtures/dap_long_show.kairos)
test-dap: build-dap
	@mkdir -p build
	$(CC) -g -I$(VM_DIR) tests/test-dap/test_dap_autonomous.c -L build -lvm_dap -lpthread \
	    -Wl,-rpath,'$$ORIGIN' -o build/test_dap_autonomous
	./build/test_dap_autonomous
	$(CC) -g -I$(VM_DIR) tests/test-dap/test_dap_step_back_inverse.c -L build -lvm_dap -lpthread \
	    -Wl,-rpath,'$$ORIGIN' -o build/test_dap_step_back_inverse
	./build/test_dap_step_back_inverse
	$(CC) -g -I$(VM_DIR) tests/test-dap/test_dap_causal_undo.c -L build -lvm_dap -lpthread \
	    -Wl,-rpath,'$$ORIGIN' -o build/test_dap_causal_undo
	./build/test_dap_causal_undo

# Genera il version-script con i simboli pubblici del debugger
$(VERSCRIPT): $(VM_SOURCES)
	@printf 'LIBVM_1.0 {\n  global:\n' > $@
	@for sym in \
	    vm_run_from_string \
	    vm_run_from_string_quiet \
	    vm_debug_new \
	    vm_debug_free \
	    vm_debug_start \
	    vm_debug_stop \
	    vm_debug_step \
	    vm_debug_step_thread \
	    vm_debug_step_back \
	    vm_debug_step_back_thread \
	    vm_debug_continue \
	    vm_debug_continue_inverse \
	    vm_debug_undo_causal \
	    vm_debug_undo_causal_line \
	    vm_debug_find_action \
	    vm_debug_find_action_thread \
	    vm_debug_causal_preview_json_ext \
	    vm_debug_goto_line \
	    vm_debug_set_breakpoint \
	    vm_debug_clear_breakpoint \
	    vm_debug_clear_all_breakpoints \
	    vm_debug_dump_json_ext \
	    vm_debug_vars_json_ext \
	    vm_debug_vars_json_thread_ext \
	    vm_debug_threads_json_ext \
	    vm_debug_history_json_ext \
	    vm_debug_focus_thread \
	    vm_debug_report_ext \
	    vm_debug_error_ext \
	    vm_debug_output_ext; do \
	        printf '    %s;\n' $$sym >> $@; \
	done
	@printf '  local:\n    *;\n};\n' >> $@

run: build-release
ifndef FILE
	$(error Specifica il file senza spazi intorno a = — es.: make run FILE=examples/example_login.kairos — non "FILE = ...")
endif
	@echo "$(CYAN)Running: $(FILE)$(RESET)"
	$(PYTHON) -m src.kairos $(FILE) --dump-bytecode

# tests/*.kairos + examples/; esclusi: tests/fixtures/; esempi noti non validi in suite.
KAIROS_EXCLUDE :=
KAIROS_FILES := $(filter-out $(KAIROS_EXCLUDE),$(sort $(wildcard tests/*.kairos examples/*.kairos lossless/*.kairos)))

test: build-release
	@echo "$(CYAN)=== Test suite (.kairos in tests/ + examples/) ===$(RESET)"
	@passed=0; failed=0; errors=""; \
	for f in $(KAIROS_FILES); do \
		name=$$(basename $$f); \
		output=$$(timeout 5s $(PYTHON) -m src.kairos $$f --dump-bytecode 2>&1); \
		status=$$?; \
		if [ $$status -eq 124 ]; then \
			echo "  $(RED)TIMEOUT$(RESET)  $$name"; \
			errors="$$errors\n--- $$name ---\nTest interrotto per timeout (5s)\n"; \
			failed=$$((failed+1)); \
		elif [ $$status -ne 0 ]; then \
			echo "  $(RED)FAIL$(RESET)  $$name (exit $$status)"; \
			errors="$$errors\n--- $$name ---\n$$output\n"; \
			failed=$$((failed+1)); \
		elif echo "$$output" | grep -qiE "\\<error\\>|DELOCAL.*errato|stack overflow|assertion|\\[VM\\].*sconosciuta|\\[ERRORE\\]"; then \
			echo "  $(RED)FAIL$(RESET)  $$name"; \
			errors="$$errors\n--- $$name ---\n$$output\n"; \
			failed=$$((failed+1)); \
		else \
			echo "  $(GREEN)PASS$(RESET)  $$name"; \
			passed=$$((passed+1)); \
		fi; \
	done; \
	echo ""; \
	echo "$(CYAN)Results: $(GREEN)$$passed PASS$(RESET) / $(RED)$$failed FAIL$(RESET)"; \
	if [ $$failed -gt 0 ]; then \
		echo ""; \
		echo "$(RED)Error details:$(RESET)"; \
		printf "$$errors"; \
		exit 1; \
	fi

# Ogni programma di test_error/ deve fermarsi con un errore etichettato
# ([LEXER], [PARSER], [STATIC], [LOCAL], [VM]); quelli *_ok.kairos devono girare.
test-error: build-release
	@echo "$(CYAN)=== Programs with errors (test_error/) ===$(RESET)"
	@passed=0; failed=0; \
	for f in test_error/*.kairos; do \
		name=$$(basename $$f); \
		output=$$(timeout 20s $(PYTHON) -m src.kairos $$f 2>&1); \
		if echo "$$output" | grep -qE "^\[(LEXER|PARSER|STATIC|LOCAL|VM)\]"; then got=err; else got=ok; fi; \
		case $$name in *_ok.kairos) want=ok;; *) want=err;; esac; \
		if [ $$got = $$want ]; then passed=$$((passed+1)); \
		else echo "  $(RED)FAIL$(RESET)  $$name (expected $$want)"; failed=$$((failed+1)); fi; \
	done; \
	rm -f bytecode.txt; \
	echo "$(CYAN)Results: $(GREEN)$$passed PASS$(RESET) / $(RED)$$failed FAIL$(RESET)"; \
	[ $$failed -eq 0 ]

# PyInstaller standalone app (rinominato da `release` per non confondersi con la build libvm).
release-app: release check-pyinstaller
	@echo "$(CYAN)Build kairos standalone (PyInstaller)...$(RESET)"
	@mkdir -p $(DIST_DIR)
	$(PYINSTALLER) --onefile \
		--log-level ERROR \
		--distpath $(DIST_DIR) \
		--workpath build/pyinstaller-work \
		--specpath build \
		--name kairos \
		--add-binary "$(abspath $(LIBVM)):." \
		$(SRC_DIR)/kairos.py
	@echo "$(GREEN)kairos OK: $(DIST_DIR)$(RESET)"

# Requisiti di SISTEMA, da avere prima di tutto il resto (si installano con il
# gestore pacchetti; es. Debian/Ubuntu: sudo apt install build-essential python3 python3-venv).
check-system:
	@missing=0; \
	for tool in make $(CC) python3; do \
		command -v $$tool >/dev/null 2>&1 || { echo "$(RED)Missing '$$tool'$(RESET)"; missing=1; }; \
	done; \
	python3 -c "import venv, ensurepip" 2>/dev/null || { echo "$(RED)Missing the Python venv/ensurepip module (Debian/Ubuntu: sudo apt install python3-venv)$(RESET)"; missing=1; }; \
	if [ $$missing -ne 0 ]; then \
		echo ""; \
		echo "$(YELLOW)System requirements: make, gcc, python3 (with venv).$(RESET)"; \
		echo "$(YELLOW)Debian/Ubuntu: sudo apt install build-essential python3 python3-venv$(RESET)"; \
		echo "$(YELLOW)Fedora: sudo dnf install gcc make python3$(RESET)   Arch: sudo pacman -S base-devel python$(RESET)"; \
		exit 1; \
	fi; \
	echo "$(GREEN)System requirements OK$(RESET)"

install-deps: check-system
	@echo "$(CYAN)Creating the venv and installing the dependencies...$(RESET)"
	python3 -m venv venv
	./venv/bin/pip install --upgrade pip
	./venv/bin/pip install ply pyinstaller
	@echo "$(GREEN)Dependencies installed$(RESET)"

# Requisiti per compilare la VM e far girare i programmi.
check-deps:
	@command -v $(CC) >/dev/null 2>&1 || (echo "$(RED)Compiler '$(CC)' not found. Run: make check-system$(RESET)" && exit 1)
	@test -f $(PYTHON) || (echo "$(RED)venv not found. Run: make install-deps$(RESET)" && exit 1)
	@$(PYTHON) -c "import ply" 2>/dev/null || \
		(echo "$(RED)ply not found in the venv. Run: make install-deps$(RESET)" && exit 1)

# Requisito in piu' per costruire l'app e i pacchetti.
check-pyinstaller: check-deps
	@test -x $(PYINSTALLER) || \
		(echo "$(RED)pyinstaller not found in ./venv/bin. Run: make install-deps$(RESET)" && exit 1)

clean:
	@echo "$(YELLOW)Cleaning...$(RESET)"
	rm -f $(LIBVM) $(LIBVM_DAP) $(VERSCRIPT) build/test_dap_autonomous
	rm -rf build/pyinstaller-work build/dist
	rm -rf $(SRC_DIR)/build $(SRC_DIR)/dist $(SRC_DIR)/__pycache__ $(SRC_DIR)/*.spec
	rm -f $(SRC_DIR)/parser.out $(SRC_DIR)/parsetab.py
	find . -name "*.pyc" -delete
	find . -name "__pycache__" -type d -exec rm -rf {} + 2>/dev/null; true
	@echo "$(GREEN)Clean done$(RESET)"

help:
	@echo ""
	@echo "$(CYAN)Kairos — Toolchain (gcc)$(RESET)"
	@echo ""
	@echo "  $(GREEN)make$(RESET)                          libvm.so release build (default; fully optimized)"
	@echo "  $(GREEN)make release$(RESET)                  libvm.so ($(CC) -O3 -march=native -flto -DNDEBUG)"
	@echo "  $(GREEN)make build$(RESET)                    portable libvm.so ($(CC) -O2, no -march=native/-flto)"
	@echo "  $(GREEN)make build-dap$(RESET)                Build libvm_dap.so (debugger)"
	@echo "  $(GREEN)make test-dap$(RESET)                 C tests of the debugger"
	@echo "  $(GREEN)make run FILE=<f.kairos>$(RESET)       Run one Kairos program"
	@echo "  $(GREEN)make test$(RESET)                     tests/*.kairos + examples/ + lossless/"
	@echo "  $(GREEN)make test-error$(RESET)               test_error/: every program stops with its error"
	@echo "  $(GREEN)make release-app$(RESET)              Build the standalone kairos app with PyInstaller"
	@echo "  $(GREEN)make check-system$(RESET)             Check the system requirements (gcc, make, python3-venv)"
	@echo "  $(GREEN)make install-deps$(RESET)             Check the requirements, create the venv and install the dependencies"
	@echo "  $(GREEN)make clean$(RESET)                    Remove build artifacts"
	@echo ""
	@echo "  $(YELLOW)release: -O3 -march=native -flto (libvm tuned for this CPU; packages use MARCH=-march=x86-64).$(RESET)"
	@echo "  $(YELLOW)build:   -O2, portable.$(RESET)"
	@echo ""
