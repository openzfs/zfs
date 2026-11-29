# SPDX-License-Identifier: CDDL-1.0

# libunit.la includes munit and any additional tools that apply to all tests
libunit_la_CFLAGS = $(AM_CFLAGS)

noinst_LTLIBRARIES += libunit.la
libunit_la_SOURCES = \
	%D%/mock_dmu.c \
	%D%/mock_dmu.h \
	%D%/mock_spa.c \
	%D%/munit.c \
	%D%/munit.h \
	%D%/unit.c \
	%D%/unit.h


# all unit test binaries. these are run when you run `make unit`
UNIT_TESTS = \
	%D%/test_zap \
	%D%/test_namecheck \
	%D%/test_btree \
	%D%/test_fletcher \
	%D%/test_sha2 \
	%D%/test_cityhash \
	%D%/test_nvpair \
	%D%/test_backtrace \
	%D%/test_timer \
	%D%/test_zfs_file \
	%D%/test_indirect_mapping \
	%D%/test_zio_crypt_slot \
	%D%/test_dsl_crypt_slot_name \
	%D%/test_dsl_crypt_slot_params \
	%D%/test_dsl_crypt_params_slot \
	%D%/test_dsl_crypt_slot_wrap_parse \
	%D%/test_zfs_prop_keyslot_location
if BUILD_LINUX
UNIT_TESTS += %D%/test_fmd_timer
endif

# extra test binaries. not unit/correctness tests as such, but use the same
# framework. not run by `make unit`, but will work with `T=` etc
EXTRA_TESTS = \
	%D%/test_nvpair_stress

noinst_PROGRAMS = $(UNIT_TESTS) $(EXTRA_TESTS)


%C%_test_zap_CFLAGS = $(AM_CFLAGS)

nodist_%C%_test_zap_SOURCES = \
	module/zfs/zap.c \
	module/zfs/zap_fat.c \
	module/zfs/zap_impl.c \
	module/zfs/zap_micro.c \
	module/zfs/zap_leaf.c \
	module/zfs/zap_tiny.c \
	module/zfs/u8_textprep.c

%C%_test_zap_SOURCES = \
	%D%/test_zap.c

%C%_test_zap_LDADD = \
	libspl.la \
	libbtree.la \
	libunit.la


%C%_test_namecheck_CFLAGS = $(AM_CFLAGS)

nodist_%C%_test_namecheck_SOURCES = \
	module/zcommon/zfs_namecheck.c

%C%_test_namecheck_SOURCES = \
	%D%/test_namecheck.c

%C%_test_namecheck_LDADD = \
	libspl.la \
	libunit.la


%C%_test_btree_CFLAGS = $(AM_CFLAGS)

nodist_%C%_test_btree_SOURCES = \
	module/avl/avl.c \
	module/zfs/btree.c

%C%_test_btree_SOURCES = \
	%D%/test_btree.c

%C%_test_btree_LDADD = \
	libspl.la \
	libunit.la


%C%_test_fletcher_CFLAGS = $(AM_CFLAGS)

nodist_%C%_test_fletcher_SOURCES = \
	module/zcommon/zfs_fletcher.c \
	module/zcommon/zfs_fletcher_aarch64_neon.c \
	module/zcommon/zfs_fletcher_avx512.c \
	module/zcommon/zfs_fletcher_intel.c \
	module/zcommon/zfs_fletcher_sse.c \
	module/zcommon/zfs_fletcher_superscalar.c \
	module/zcommon/zfs_fletcher_superscalar4.c

%C%_test_fletcher_SOURCES = \
	%D%/test_fletcher.c

%C%_test_fletcher_LDADD = \
	libspl.la \
	libunit.la


%C%_test_sha2_CFLAGS = $(AM_CFLAGS)

nodist_%C%_test_sha2_SOURCES = \
	module/zfs/zfs_impl.c

%C%_test_sha2_SOURCES = \
	%D%/test_sha2.c

%C%_test_sha2_LDADD = \
	libicp.la \
	libspl.la \
	libunit.la


%C%_test_cityhash_CFLAGS = $(AM_CFLAGS)

nodist_%C%_test_cityhash_SOURCES = \
	module/zcommon/cityhash.c

%C%_test_cityhash_SOURCES = \
	%D%/test_cityhash.c

%C%_test_cityhash_LDADD = \
	libunit.la \
	libspl.la


%C%_test_nvpair_CFLAGS = $(AM_CFLAGS) $(LIBTIRPC_CFLAGS)

nodist_%C%_test_nvpair_SOURCES = \
	module/nvpair/nvpair.c \
	module/nvpair/fnvpair.c \
	module/nvpair/nvpair_alloc_fixed.c \
	lib/libnvpair/nvpair_alloc_system.c \
	lib/libnvpair/libnvpair.c

%C%_test_nvpair_SOURCES = \
	%D%/test_nvpair.c

%C%_test_nvpair_LDADD = \
	libspl.la \
	$(LIBTIRPC_LIBS) \
	libunit.la


%C%_test_backtrace_CFLAGS = $(AM_CFLAGS)

%C%_test_backtrace_SOURCES = \
	%D%/test_backtrace.c

%C%_test_backtrace_LDADD = \
	libunit.la \
	libspl.la


%C%_test_timer_CFLAGS = $(AM_CFLAGS)

%C%_test_timer_SOURCES = \
	%D%/test_timer.c

%C%_test_timer_LDADD = \
	libunit.la \
	libspl.la


%C%_test_zfs_file_CFLAGS = $(AM_CFLAGS)

%C%_test_zfs_file_SOURCES = \
	lib/libzpool/zfs_file_os.c \
	%D%/test_zfs_file.c

%C%_test_zfs_file_LDADD = \
	libunit.la \
	libspl.la


%C%_test_indirect_mapping_CFLAGS = $(AM_CFLAGS)

nodist_%C%_test_indirect_mapping_SOURCES = \
	module/zfs/vdev_indirect_mapping.c

%C%_test_indirect_mapping_SOURCES = \
	%D%/test_indirect_mapping.c

%C%_test_indirect_mapping_LDADD = \
	libspl.la \
	libunit.la


%C%_test_zio_crypt_slot_CFLAGS = $(AM_CFLAGS) $(LIBTIRPC_CFLAGS)

%C%_test_zio_crypt_slot_SOURCES = \
	%D%/test_zio_crypt_slot.c

%C%_test_zio_crypt_slot_LDADD = \
	libzpool.la \
	libzfs_core.la \
	libspl.la \
	libunit.la


%C%_test_dsl_crypt_slot_name_CFLAGS = $(AM_CFLAGS) $(LIBTIRPC_CFLAGS)

%C%_test_dsl_crypt_slot_name_SOURCES = \
	%D%/test_dsl_crypt_slot_name.c

%C%_test_dsl_crypt_slot_name_LDADD = \
	libzpool.la \
	libzfs_core.la \
	libspl.la \
	libunit.la


%C%_test_dsl_crypt_slot_params_CFLAGS = $(AM_CFLAGS) $(LIBTIRPC_CFLAGS)

%C%_test_dsl_crypt_slot_params_SOURCES = \
	%D%/test_dsl_crypt_slot_params.c

%C%_test_dsl_crypt_slot_params_LDADD = \
	libzpool.la \
	libzfs_core.la \
	libspl.la \
	libunit.la


%C%_test_dsl_crypt_params_slot_CFLAGS = $(AM_CFLAGS) $(LIBTIRPC_CFLAGS)

%C%_test_dsl_crypt_params_slot_SOURCES = \
	%D%/test_dsl_crypt_params_slot.c

%C%_test_dsl_crypt_params_slot_LDADD = \
	libzpool.la \
	libzfs_core.la \
	libnvpair.la \
	libspl.la \
	libunit.la


%C%_test_dsl_crypt_slot_wrap_parse_CFLAGS = $(AM_CFLAGS) $(LIBTIRPC_CFLAGS)

%C%_test_dsl_crypt_slot_wrap_parse_SOURCES = \
	%D%/test_dsl_crypt_slot_wrap_parse.c

%C%_test_dsl_crypt_slot_wrap_parse_LDADD = \
	libzpool.la \
	libzfs_core.la \
	libspl.la \
	libunit.la


%C%_test_zfs_prop_keyslot_location_CFLAGS = $(AM_CFLAGS) $(LIBTIRPC_CFLAGS)

%C%_test_zfs_prop_keyslot_location_SOURCES = \
	%D%/test_zfs_prop_keyslot_location.c

%C%_test_zfs_prop_keyslot_location_LDADD = \
	libzpool.la \
	libzfs_core.la \
	libspl.la \
	libunit.la


%C%_test_nvpair_stress_CFLAGS = $(AM_CFLAGS) $(LIBTIRPC_CFLAGS)

nodist_%C%_test_nvpair_stress_SOURCES = \
	module/nvpair/nvpair.c \
	module/nvpair/fnvpair.c \
	lib/libnvpair/nvpair_alloc_system.c

%C%_test_nvpair_stress_SOURCES = \
	%D%/test_nvpair_stress.c

%C%_test_nvpair_stress_LDADD = \
	libspl.la \
	$(LIBTIRPC_LIBS) \
	libunit.la


%C%_test_fmd_timer_CFLAGS = $(AM_CFLAGS) $(LIBUUID_CFLAGS)
%C%_test_fmd_timer_CPPFLAGS = $(AM_CPPFLAGS) -I$(srcdir)/cmd/zed

nodist_%C%_test_fmd_timer_SOURCES = \
	cmd/zed/agents/fmd_api.c \
	cmd/zed/agents/fmd_serd.c

%C%_test_fmd_timer_SOURCES = \
	%D%/test_fmd_timer.c

%C%_test_fmd_timer_LDADD = \
	libnvpair.la \
	libunit.la \
	libspl.la

%C%_test_fmd_timer_LDADD += -lrt $(LIBUUID_LIBS)


# test run and coverage targets below
PHONY += unit unit-coverage unit-coverage-html

_unit_run_%: %D%/%
	@echo "  UNITTEST $<" ; $< $(TOPT)

# note: any changes in switches to lcov or genhtml must be carefully checked
#       on 1.x and 2.x; the current option set is carefully chosen to allow
#       both to work sensibly

# .info is marked PRECIOUS, because its usually only created as an intermediate
# from one of the unit phony targets, but once it exists there's no point
# remaking it until and unless the test binary itself changes
.PRECIOUS: %D%/%.info
%D%/%.info: %D%/%
	@-${RM} $@
	@${LCOV} --quiet --quiet --zerocounters --directory $(top_srcdir)
	@echo "  UNITTEST $<" ; $< $(TOPT)
	@${LCOV} --quiet --quiet --capture  \
		--test-name $(notdir $<) \
		--directory $(top_srcdir) \
		--output-file $@ \
		--rc lcov_branch_coverage=1 \
		--rc geninfo_unexecuted_blocks=1 \
		$(addprefix --include $(abs_top_builddir)/, $(call \
		    $(join $(join nodist_%C%_, $(notdir $<)), _SOURCES))) \
		2>/dev/null

_unit_coverage_%: %D%/%.info
	@scripts/coverage_report.pl $<

_unit_coverage_html_%: %D%/%.info
	@-${RM} -r $(subst .info,_coverage, $<)
	@${GENHTML} --quiet -quiet \
		--rc lcov_branch_coverage=1 \
		--rc check_data_consistency=0 \
		--output-directory $(subst .info,_coverage, $<) \
		$< \
		2>/dev/null
	@echo "coverage results:" \
		"file://$(realpath %D%)/$(subst .info,_coverage,$(notdir $<))/index.html"

CLEAN_LOCAL += unit-clean-local
unit-clean-local:
	-${RM} -r %D%/*.info %D%/*_coverage/

_UNIT_ALL_TARGETS = $(notdir $(UNIT_TESTS))
_UNIT_FIND_TARGET = \
	$(foreach cmd, $(UNIT_TESTS) $(EXTRA_TESTS), \
		$(if $(filter $(join test_, $(1)), $(notdir $(cmd))), \
			$(notdir $(cmd))))

_UNIT_TARGETS = $(if $(T), \
	$(call _UNIT_FIND_TARGET, $(T)), $(call _UNIT_ALL_TARGETS))

unit: $(addprefix _unit_run_, $(_UNIT_TARGETS))
	@$(if $^, true, echo "ERROR: couldn't find unit test: $(T)" && false)

if CODE_COVERAGE_ENABLED
unit-coverage: $(addprefix _unit_coverage_, $(_UNIT_TARGETS))
	@$(if $^, true, echo "ERROR: couldn't find unit test: $(T)" && false)
unit-coverage-html: $(addprefix _unit_coverage_html_, $(_UNIT_TARGETS))
	@$(if $^, true, echo "ERROR: couldn't find unit test: $(T)" && false)
else
unit-coverage:
	@echo "unit test coverage not enabled."
	@echo "re-run configure with --enable-code-coverage"
	@false
unit-coverage-html: unit-coverage
endif
