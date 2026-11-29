#             __________               __   ___.
#   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
#   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
#   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
#   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
#                     \/            \/     \/    \/            \/
#

# libdemac
DEMACLIB := $(CODECDIR)/libdemac.a
DEMACLIB_SRC := $(call preprocess, $(RBCODECLIB_DIR)/codecs/demac/libdemac/SOURCES)
DEMACLIB_OBJ := $(call c2obj, $(DEMACLIB_SRC))
OTHER_SRC += $(DEMACLIB_SRC)
ifeq ($(ARCH),arch_arm)
OTHER_SRC += $(RBCODECLIB_DIR)/codecs/demac/libdemac/udiv32_arm-pre.S
endif
DEMACLIB_PRE := $(subst .a,-pre.a,$(DEMACLIB))
DEMACLIB_OBJ_PRE := $(subst udiv32_arm.o,udiv32_arm-pre.o,$(DEMACLIB_OBJ))

$(DEMACLIB_PRE): $(DEMACLIB_OBJ_PRE)
	$(SILENT)$(shell rm -f $@)
	$(call PRINTS,AR $(@F))$(AR) rcs $@ $^ >/dev/null

$(DEMACLIB): $(DEMACLIB_OBJ)
	$(SILENT)$(shell rm -f $@)
	$(call PRINTS,AR $(@F))$(AR) rcs $@ $^ >/dev/null

# udiv32_arm.S includes ape_free_iram.h (made from a first link of the codec)
# only when this condition holds; ask the preprocessor, as the header can't be
# built before compiling everything else.
ifeq ($(ARCH),arch_arm)
APE_FREE_IRAM := $(shell printf '$(_hash_)if defined(USE_IRAM) && ARM_ARCH < 5\nyes\n$(_hash_)endif\n' | \
	$(CC) $(call nodeps,$(CODECFLAGS)) -E -P -x c -include config.h - 2>/dev/null)
ifeq (yes,$(strip $(APE_FREE_IRAM)))
$(filter %/udiv32_arm.o,$(DEMACLIB_OBJ)): | $(CODECDIR)/ape_free_iram.h
endif
endif

$(CODECDIR)/ape_free_iram.h: $(CODECDIR)/ape-pre.map
	$(call PRINTS,GEN $(@F))perl -an \
		-e 'if(/^PLUGIN_IRAM/){$$istart=hex($$F[1]);$$ilen=hex($$F[2])}' \
		-e 'if(/iend = /){$$iend=hex($$F[0]);}' \
		-e '}{if($$ilen){print"#define FREE_IRAM ".($$ilen+$$istart-$$iend)."\n";}' \
		$(CODECDIR)/ape-pre.map \
		> $@
