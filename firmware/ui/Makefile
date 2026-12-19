# firmware/ui/Makefile — standalone build for the frontend workstream:
#   make test    host tests        (cc -Wall -Werror, mock backends)
#   make target  compile the non-test sources for Cortex-M3
#                (arm-none-eabi-gcc -mcpu=cortex-m3 -mthumb -Os -c)
#
# The root Makefile integrates the same sources via ui.mk; this file exists
# so the module verifies standalone (verification standard,
# docs/rewrite/architecture.md §5).

CC  ?= cc
ARM ?= arm-none-eabi-gcc

CFLAGS    := -std=c99 -Wall -Werror -O1 -g
ARMCFLAGS := -mcpu=cortex-m3 -mthumb -Os -std=c99 -Wall -Werror

UI_SRCS := ui.c \
           settings_schema.c \
           screens/boot_screen.c \
           screens/menu_screen.c \
           screens/browser_screen.c \
           screens/browser_folder.c \
           screens/player_screen.c \
           screens/settings_screen.c \
           screens/eq_screen.c \
           screens/controls_screen.c

BUILD := build

# The host suite and its file list live in tests/run_tests.sh (the list here
# had fallen behind the screens and no longer built).
test:
	sh tests/run_tests.sh

target:
	mkdir -p $(BUILD)/target
	@for f in $(UI_SRCS); do \
	    echo "CC(target) $$f"; \
	    $(ARM) $(ARMCFLAGS) -I. -c $$f -o $(BUILD)/target/$$(basename $$f .c).o || exit 1; \
	done

clean:
	rm -rf $(BUILD)

.PHONY: test target clean
