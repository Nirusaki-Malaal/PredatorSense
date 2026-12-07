# External build wrapper; kernel-side rules live in Kbuild.
KVER ?= $(shell uname -r)
KDIR ?= /lib/modules/$(KVER)/build
BACKEND ?= auto
BINDGEN ?= $(shell command -v bindgen 2>/dev/null || echo /usr/local/lib/predator-sense/bindgen)
.PHONY: all clean
all:
	@if [ "$(BACKEND)" = "rust" ] || { [ "$(BACKEND)" = "auto" ] && [ -f "$(KDIR)/rust/libkernel.rmeta" ]; }; then \
		test -f "$(KDIR)/rust/libkernel.rmeta" || { echo "CONFIG_RUST=y and prepared Rust metadata are required for BACKEND=rust"; exit 1; }; \
		BINDGEN="$(BINDGEN)" bash ./generate-bindings.sh "$(KDIR)" "$(CURDIR)/bindings_generated.rs" && \
		python3 ./abi_check.py "$(KDIR)" "$(CURDIR)/bindings_generated.rs" && \
		$(MAKE) -C "$(KDIR)" M="$(CURDIR)" PREDATOR_USE_C=0 modules; \
	elif [ "$(BACKEND)" = "c" ] || [ "$(BACKEND)" = "auto" ]; then \
		echo "Note: building C fallback module (BACKEND=$(BACKEND))."; \
		$(MAKE) -C "$(KDIR)" M="$(CURDIR)" PREDATOR_USE_C=1 modules; \
	else \
		echo "Invalid BACKEND=$(BACKEND); expected auto, rust, or c." >&2; exit 2; \
	fi
clean:
	$(MAKE) -C "$(KDIR)" M="$(CURDIR)" clean
