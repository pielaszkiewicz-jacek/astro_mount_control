# Astro Mount Controller — wygodny Makefile deweloperski.
# Właściwa kompilacja odbywa się przez CMake (zob. CMakeLists.txt).

SHELL := /bin/bash

# Katalog lokalny kontrolera w katalogu domowym użytkownika.
# Można go nadpisać zmienną środowiskową ASTRO_MOUNT_HOME.
ASTRO_MOUNT_HOME ?= $(HOME)/astro-mount-controller
LOCALUSER_DIR := $(ASTRO_MOUNT_HOME)

.PHONY: all build localuser localuser-clean clean

all: build

# Buduje projekt przez CMake i umieszcza binarki w build/bin.
build:
	@mkdir -p build
	@cd build && cmake .. -DCMAKE_BUILD_TYPE=Release && make -j$$(nproc)

# Tworzy katalog kontrolera w katalogu domowym użytkownika i kopiuje do niego
# wszystkie wymagane zasoby: konfigurację, binarki, bazę danych, certyfikaty,
# skrypty oraz frontend webowy: nowe UI (web.2) i starsze UI (web),
# bez node_modules i .env.
localuser:
	@echo "== Lokalna instalacja kontrolera =="
	@echo "  Katalog docelowy: $(LOCALUSER_DIR)"
	@mkdir -p "$(LOCALUSER_DIR)"/bin \
	          "$(LOCALUSER_DIR)"/config/mount \
	          "$(LOCALUSER_DIR)"/config/dome \
	          "$(LOCALUSER_DIR)"/config/derotator \
	          "$(LOCALUSER_DIR)"/config/focuser \
	          "$(LOCALUSER_DIR)"/config/power \
	          "$(LOCALUSER_DIR)"/config/sequencer \
	          "$(LOCALUSER_DIR)"/config/pec \
	          "$(LOCALUSER_DIR)"/config/st4guider \
	          "$(LOCALUSER_DIR)"/config/weather \
	          "$(LOCALUSER_DIR)"/config/gps \
	          "$(LOCALUSER_DIR)"/config/pidcal \
	          "$(LOCALUSER_DIR)"/config/camera \
	          "$(LOCALUSER_DIR)"/config/pulley \
	          "$(LOCALUSER_DIR)"/config/notifications \
	          "$(LOCALUSER_DIR)"/config/backup \
	          "$(LOCALUSER_DIR)"/data \
	          "$(LOCALUSER_DIR)"/logs \
	          "$(LOCALUSER_DIR)"/run \
	          "$(LOCALUSER_DIR)"/certs \
	          "$(LOCALUSER_DIR)"/scripts
	# Binaria są podmieniane przez rm + cp: zwykłe 'cp' na plik, który jest
	# aktualnie uruchomiony (usługa systemd), kończy się błędem
	# "Text file busy" (ETXTBSY) i po cichu zostawiał starą binarkę.
	# rm usuwa wpis katalogowy (działa też na działającym pliku), a cp tworzy
	# nowy plik z nowym inode; usługa nadal działa na starej wersji aż do
	# restartu (scripts/restart_services.sh).
	@if [ -d build/bin ]; then \
	    for f in build/bin/astro_*; do \
	        [ -f "$$f" ] || continue; \
	        dest="$(LOCALUSER_DIR)/bin/$$(basename "$$f")"; \
	        rm -f "$$dest"; \
	        if cp -v "$$f" "$$dest"; then :; else \
	            echo "  BŁĄD: nie udało się skopiować $$f → $$dest"; exit 1; \
	        fi; \
	        chmod 755 "$$dest" || true; \
	    done; \
	else \
	    echo "  UWAGA: brak build/bin — uruchom najpierw 'make build'."; \
	fi
	@if [ -d config ]; then \
	    for sub in mount dome derotator focuser power sequencer pec st4guider weather gps pidcal camera pulley notifications; do \
	        if [ -d "config/$$sub" ]; then \
	            find "config/$$sub" -maxdepth 1 -type f -name '*.json' \
	                ! -name '*[0-9][0-9][0-9][0-9]-[0-9][0-9]-[0-9][0-9]*' \
	                -exec cp -v {} "$(LOCALUSER_DIR)"/config/$$sub/ \; ; \
	        fi; \
	    done; \
	fi
	# Dane użytkownika (baza obiektów) nie mogą być nadpisywane przy aktualizacji.
	# Kopiujemy wyłącznie pliki, które jeszcze nie istnieją w katalogu docelowym
	# (cp -n / --no-clobber), aby ponowne uruchomienie 'make localuser' nie
	# niszczyło zgromadzonych danych.
	@if [ -d data ]; then cp -vn data/* "$(LOCALUSER_DIR)"/data/ 2>/dev/null || true; fi
	@if [ -f astronomy_objects.db ]; then cp -vn astronomy_objects.db "$(LOCALUSER_DIR)"/data/ 2>/dev/null || true; fi
	@if [ -d certs ]; then cp -v certs/* "$(LOCALUSER_DIR)"/certs/ 2>/dev/null || true; fi
	@if [ -d scripts ]; then cp -av scripts/. "$(LOCALUSER_DIR)"/scripts/ 2>/dev/null || true; fi
	@if [ -d proto ]; then \
	    mkdir -p "$(LOCALUSER_DIR)"/proto; \
	    cp -v proto/*.proto "$(LOCALUSER_DIR)"/proto/ 2>/dev/null || true; \
	fi
	@if [ -d db/proto ]; then \
	    mkdir -p "$(LOCALUSER_DIR)"/db/proto; \
	    cp -v db/proto/*.proto "$(LOCALUSER_DIR)"/db/proto/ 2>/dev/null || true; \
	fi
	@if [ -d dome/proto ]; then \
	    mkdir -p "$(LOCALUSER_DIR)"/dome/proto; \
	    cp -v dome/proto/*.proto "$(LOCALUSER_DIR)"/dome/proto/ 2>/dev/null || true; \
	fi
	@if [ -d derotator/proto ]; then \
	    mkdir -p "$(LOCALUSER_DIR)"/derotator/proto; \
	    cp -v derotator/proto/*.proto "$(LOCALUSER_DIR)"/derotator/proto/ 2>/dev/null || true; \
	fi
	@if [ -d web.2 ]; then \
	    echo "  Kopiuję katalog web.2/ (nowe UI, bez node_modules i .env)..."; \
	    mkdir -p "$(LOCALUSER_DIR)"/web.2; \
	    tar --exclude='web.2/proxy/node_modules' --exclude='web.2/proxy/.env' \
	        -C . -cf - web.2 | tar -C "$(LOCALUSER_DIR)" -xf -; \
	fi
	@if [ -d web ]; then \
	    echo "  Kopiuję katalog web/ (starsze UI, bez node_modules i .env)..."; \
	    mkdir -p "$(LOCALUSER_DIR)"/web; \
	    tar --exclude='web/proxy/node_modules' --exclude='web/proxy/.env' \
	        -C . -cf - web | tar -C "$(LOCALUSER_DIR)" -xf -; \
	fi
	@echo ""
	@echo "== Gotowe =="
	@echo "  Katalog:      $(LOCALUSER_DIR)"
	@echo "  Binarki:      $(LOCALUSER_DIR)/bin"
	@echo "  Konfiguracja: $(LOCALUSER_DIR)/config"
	@echo "  Baza danych:  $(LOCALUSER_DIR)/data"
	@echo "  Skrypty:      $(LOCALUSER_DIR)/scripts"
	@echo "  Proto (gRPC): $(LOCALUSER_DIR)/proto"
	@echo ""
	@echo "  Uruchomienie: $(LOCALUSER_DIR)/scripts/astro_env.sh start"
	@echo "  Skrypt domyślnie używa tego katalogu (ASTRO_MOUNT_HOME)."
	@echo "  Inny katalog: export ASTRO_MOUNT_HOME=/sciezka/do/katalogu"

# Usuwa katalog lokalny kontrolera.
localuser-clean:
	@echo "Usuwam katalog lokalny: $(LOCALUSER_DIR)"
	@rm -rf "$(LOCALUSER_DIR)"

clean:
	@rm -rf build
