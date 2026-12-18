# SPDX-License-Identifier: CDDL-1.0
CLEANFILES =
dist_noinst_DATA =
INSTALL_DATA_HOOKS =
INSTALL_EXEC_HOOKS =
ALL_LOCAL =
CLEAN_LOCAL =
CHECKS = shellcheck checkbashisms

include $(top_srcdir)/config/Rules.am
include $(top_srcdir)/config/CppCheck.am
include $(top_srcdir)/config/Shellcheck.am
include $(top_srcdir)/config/Substfiles.am
include $(top_srcdir)/scripts/Makefile.am

ACLOCAL_AMFLAGS = -I config

SUBDIRS = include
if BUILD_LINUX
include $(srcdir)/%D%/rpm/Makefile.am
endif

if CONFIG_USER
include $(srcdir)/%D%/cmd/Makefile.am
include $(srcdir)/%D%/contrib/Makefile.am
include $(srcdir)/%D%/etc/Makefile.am
include $(srcdir)/%D%/lib/Makefile.am
include $(srcdir)/%D%/man/Makefile.am
include $(srcdir)/%D%/tests/Makefile.am

# Libtool finalizes installed programs against the installed libraries.
install-binPROGRAMS install-sbinPROGRAMS install-zfsexecPROGRAMS \
install-mounthelperPROGRAMS install-pammoduleLTLIBRARIES \
install-scripts_zfs_tests_binPROGRAMS \
install-scripts_zfs_tests_functional_cp_filesPROGRAMS \
install-scripts_zfs_tests_functional_hkdfPROGRAMS \
install-scripts_zfs_tests_functional_libzfsPROGRAMS \
install-scripts_zfs_tests_functional_tmpfilePROGRAMS \
install-scripts_zfs_tests_functional_vdev_diskPROGRAMS: | install-libLTLIBRARIES

if BUILD_LINUX
include $(srcdir)/%D%/udev/Makefile.am
endif
endif
if CONFIG_KERNEL
SUBDIRS += module

CPPCHECKDIRS += module

extradir = $(prefix)/src/zfs-$(VERSION)
extra_HEADERS = zfs.release.in zfs_config.h.in
endif

dist_noinst_DATA += autogen.sh copy-builtin
dist_noinst_DATA += AUTHORS CODE_OF_CONDUCT.md COPYRIGHT LICENSE META NEWS NOTICE
dist_noinst_DATA += README.md RELEASES.md
dist_noinst_DATA += module/lua/README.zfs module/os/linux/spl/README.md

# Include all the extra licensing information for modules
dist_noinst_DATA += module/icp/algs/skein/THIRDPARTYLICENSE
dist_noinst_DATA += module/icp/algs/skein/THIRDPARTYLICENSE.descrip
dist_noinst_DATA += module/icp/asm-x86_64/aes/THIRDPARTYLICENSE.gladman
dist_noinst_DATA += module/icp/asm-x86_64/aes/THIRDPARTYLICENSE.gladman.descrip
dist_noinst_DATA += module/icp/asm-x86_64/aes/THIRDPARTYLICENSE.openssl
dist_noinst_DATA += module/icp/asm-x86_64/aes/THIRDPARTYLICENSE.openssl.descrip
dist_noinst_DATA += module/icp/asm-x86_64/modes/THIRDPARTYLICENSE.cryptogams
dist_noinst_DATA += module/icp/asm-x86_64/modes/THIRDPARTYLICENSE.cryptogams.descrip
dist_noinst_DATA += module/icp/asm-x86_64/modes/THIRDPARTYLICENSE.openssl
dist_noinst_DATA += module/icp/asm-x86_64/modes/THIRDPARTYLICENSE.openssl.descrip
dist_noinst_DATA += module/os/linux/spl/THIRDPARTYLICENSE.gplv2
dist_noinst_DATA += module/os/linux/spl/THIRDPARTYLICENSE.gplv2.descrip
dist_noinst_DATA += module/zfs/THIRDPARTYLICENSE.cityhash
dist_noinst_DATA += module/zfs/THIRDPARTYLICENSE.cityhash.descrip

@CODE_COVERAGE_RULES@

GITREV = include/zfs_gitrev.h
CLEANFILES += $(GITREV)
PHONY += gitrev
gitrev:
	$(AM_V_GEN)cd "$(abs_top_builddir)"; \
	$(top_srcdir)/scripts/make_gitrev.sh $(GITREV)

GITREV_TARGETS := $(shell $(GREP) -rl --include="*.[ch]" $(notdir $(GITREV)) "$(abs_srcdir)"/* | sed "s|$(abs_srcdir)/||" )
$(GITREV_TARGETS): gitrev

PHONY += install-data-hook $(INSTALL_DATA_HOOKS)
install-data-hook: $(INSTALL_DATA_HOOKS)

PHONY += install-exec-hook $(INSTALL_EXEC_HOOKS)
install-exec-hook: $(INSTALL_EXEC_HOOKS)

PHONY += maintainer-clean-local
maintainer-clean-local:
	-$(RM) $(GITREV)

PHONY += distclean-local
distclean-local:
	-$(RM) -R autom4te*.cache build
	-find . \( -name SCCS -o -name BitKeeper -o -name .svn -o -name CVS \
		-o -name .pc -o -name .hg -o -name .git \) -prune -o \
		\( -name '*.orig' -o -name '*.rej' -o -name '*~' \
		-o -name '*.bak' -o -name '#*#' -o -name '.*.orig' \
		-o -name '.*.rej' -o -size 0 -o -name '*%' -o -name '.*.cmd' \
		-o -name 'core' -o -name 'Makefile' -o -name 'Module.symvers' \
		-o -name '*.order' -o -name '*.markers' -o -name '*.gcda' \
		-o -name '*.gcno' \) \
		-type f -delete

PHONY += $(CLEAN_LOCAL)
clean-local: $(CLEAN_LOCAL)

PHONY += $(ALL_LOCAL)
all-local: $(ALL_LOCAL)

dist-hook:
	$(top_srcdir)/scripts/make_gitrev.sh -D $(distdir) $(GITREV)
	$(SED) $(ac_inplace) 's/\(Release:[[:space:]]*\).*/\1$(RELEASE)/' $(distdir)/META

PHONY += codecheck $(CHECKS)
codecheck: $(CHECKS)

SHELLCHECKSCRIPTS += autogen.sh

PHONY += checkstyle
checkstyle: codecheck commitcheck

PHONY += commitcheck
commitcheck:
	$(AM_V_at)if git rev-parse --git-dir > /dev/null 2>&1; then \
		${top_srcdir}/scripts/commitcheck.sh; \
	fi

CHECKS += spdxcheck
spdxcheck:
	$(AM_V_at)$(top_srcdir)/scripts/spdxcheck.pl

if HAVE_PARALLEL
cstyle_line = -print0 | parallel -X0 ${top_srcdir}/scripts/cstyle.pl -cpP {}
else
cstyle_line = -exec ${top_srcdir}/scripts/cstyle.pl -cpP {} +
endif
CHECKS += cstyle
cstyle:
	$(AM_V_at)find $(top_srcdir) -name build -prune \
		-o -type f -name '*.[hc]' \
		! -name 'zfs_config.*' ! -name '*.mod.c' \
		! -name 'opt_global.h' ! -name '*_if*.h' \
		! -name 'zstd_compat_wrapper.h' \
		! -path './module/zstd/zstd-in.c' \
		! -path './module/zstd/lib/*' \
		! -path './include/sys/lua/*' \
		! -path './module/lua/l*.[ch]' \
		! -path './module/zfs/lz4.c' \
		! -path './tests/unit/munit.[ch]' \
		$(cstyle_line)

filter_executable = -exec test -x '{}' \; -print
CHECKS += testscheck
testscheck:
	$(AM_V_at)[ $$(find $(top_srcdir)/tests/zfs-tests -type f \
		\( -name '*.ksh' -not $(filter_executable) \) -o \
		\( -name '*.kshlib' $(filter_executable) \) -o \
		\( -name '*.shlib' $(filter_executable) \) -o \
		\( -name '*.cfg' $(filter_executable) \) | \
		tee /dev/stderr | wc -l) -eq 0 ]

#
# The ZTS scripts aren't held to all of ShellCheck, only to a few errors that
# have caused real failures in the tests or their helpers:
#   SC2070  [ -n $var ] is always true for an empty $var
#   SC2071  < and > inside [[ ]] compare strings, not numbers
#   SC2078  [[ word ]] is a constant test, e.g. [[ is_32bit ]]
#   SC2151, SC2152  return takes a single number from 0 to 255
#
# --include needs ShellCheck 0.7.0 or newer, so older versions (0.6.0 in
# RHEL 8) skip the check.
#
ZTSCHECK_CODES = SC2070,SC2071,SC2078,SC2151,SC2152
CHECKS += ztscheck
ztscheck:
if HAVE_SHELLCHECK
	$(AM_V_at)if shellcheck --version | awk '$$1 == "version:" { \
		split($$2, v, "."); ok = v[1] > 0 || v[2] >= 7 } \
		END { exit !ok }'; then \
		find $(top_srcdir)/tests/zfs-tests -type f \
		\( -name '*.ksh' -o -name '*.kshlib' -o -name '*.shlib' \
		-o -name '*.cfg' \) -print0 | xargs -0 -n 64 -P 8 \
		shellcheck --shell=ksh --format=gcc \
		--include=$(ZTSCHECK_CODES); \
	else \
		echo "skipping ztscheck because it needs shellcheck 0.7.0" \
		"or newer"; \
	fi
else
	@echo "skipping ztscheck because shellcheck is not installed"
endif

CHECKS += vcscheck
vcscheck:
	$(AM_V_at)if git rev-parse --git-dir > /dev/null 2>&1; then \
		git ls-files . --exclude-standard --others | \
		awk '{c++; print} END {if(c>0) exit 1}' ; \
	fi

CHECKS += zstdcheck
zstdcheck:
	@$(MAKE) -C module check-zstd-symbols

PHONY += lint
lint: cppcheck paxcheck

PHONY += paxcheck
paxcheck:
	$(AM_V_at)if type scanelf > /dev/null 2>&1; then \
		$(top_srcdir)/scripts/paxcheck.sh $(top_builddir); \
	else \
		echo "skipping paxcheck because scanelf is not installed"; \
	fi

CHECKS += flake8
flake8:
	$(AM_V_at)if type flake8 > /dev/null 2>&1; then \
		flake8 $(top_srcdir); \
	else \
		echo "skipping flake8 because flake8 is not installed"; \
	fi

PHONY += regen-tests
regen-tests:
	@$(MAKE) -C tests/zfs-tests/tests regen

PHONY += ctags
ctags:
	$(RM) tags
	find $(top_srcdir) -name '.?*' -prune \
		-o -type f -name '*.[hcS]' -exec ctags -a {} +

PHONY += etags
etags:
	$(RM) TAGS
	find $(top_srcdir) -name '.?*' -prune \
		-o -type f -name '*.[hcS]' -exec etags -a {} +

PHONY += cscopelist
cscopelist:
	find $(top_srcdir) -name '.?*' -prune \
		-o -type f -name '*.[hc]' -print >cscope.files

PHONY += tags
tags: ctags etags

PHONY += pkg pkg-dkms pkg-kmod pkg-utils
pkg: @DEFAULT_PACKAGE@
pkg-dkms: @DEFAULT_PACKAGE@-dkms
pkg-kmod: @DEFAULT_PACKAGE@-kmod
pkg-utils: @DEFAULT_PACKAGE@-utils

# configure is very sensitive about its "precious" variables. So do not
# include them in the configure cache. Actually a superset is excluded,
# but that's fine as the extra excludes aren't expensive to generate.
$(RPM_CONFCACHE) $(DEB_CONFCACHE)::
	$(AM_V_GEN)SRC_CONFCACHE="$(abs_builddir)/config.cache"; \
	if test -f "$@"; then \
		SRC_CONFCACHE="$(@)~"; \
		mv -f "$@" "$$SRC_CONFCACHE"; \
	fi; \
	grep -vE -e "[^=]*(build|host|target)[^=]*=" \
		-e "^ac_cv_env_" \
		"$$SRC_CONFCACHE" > $@

include config/rpm.am
include config/deb.am
include config/tgz.am

.PHONY: $(PHONY)
