#-------------------------------------------------------------------------
# Copyright 2026 IvorySQL Global Development Team
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
#
# Makefile for the PL/iSQL procedural language
#
# Portions Copyright (c) 2023-2026, IvorySQL Global Development Team
#
# src/pl/plisql/src/Makefile
#
# add the file for requirement "SQL PARSER"
#
#-------------------------------------------------------------------------

subdir = src/pl/plisql/src
top_builddir = ../../../..
include $(top_builddir)/src/Makefile.global

PGFILEDESC = "PL/iSQL - procedural language"

# Shared library parameters
NAME= plisql

# Use header files from parser/oracle firstly
override CPPFLAGS := -I. -I$(srcdir) -I $(top_srcdir)/src/include/oracle_parser $(CPPFLAGS)
SHLIB_LINK = $(filter -lintl, $(LIBS))
rpath =

OBJS = \
	$(WIN32RES) \
	pl_autonomous.o \
	pl_comp.o \
	pl_cursor_rowtype.o \
	pl_element.o \
	pl_open_record.o \
	pl_subtype.o \
	pl_exec.o \
	pl_funcs.o \
	pl_gram.o \
	pl_handler.o \
	pl_lob.o \
	pl_inline_trigger.o \
	pl_scanner.o \
	pl_subproc_function.o \
	pl_package.o \
	pl_condcomp.o \
	pl_goto.o \
	pl_savepoint.o \
	pl_exception_type.o \
	pl_collection.o \
	pl_collection_runtime.o \
	pl_colltype.o \
	$(top_builddir)/src/backend/oracle_parser/ora_scan.o

DATA = plisql.control plisql--1.0.sql


# These tests run with the types that users have by default.
ORACLE_REGRESS_OPTS = --dbname=$(PL_TESTDB) --integer-types=oracle

REGRESS = plisql_array plisql_call plisql_control plisql_copy plisql_domain \
	plisql_record plisql_cache plisql_simple plisql_transaction plisql_savepoint plisql_declared_case \
	plisql_savepoint_outer plisql_commit_cursors plisql_commit_in_transaction plisql_commit_functions plisql_ddl_commit plisql_statement_rollback plisql_error_kept_rows \
	plisql_trap plisql_trigger plisql_varprops plisql_nested_subproc \
	plisql_nested_subproc2 plisql_out_parameter plisql_type_rowtype \
	plisql_exception plisql_select_into plisql_for_loop_implicit plisql_autonomous plisql_caller_mode plisql_sqlcode plisql_error_stack plisql_deterministic plisql_bugs plisql_rownum \
	plisql_package_type_record plisql_execute_immediate \
	plisql_package_type_table plisql_composite_constructor \
	plisql_collection_ops plisql_collection_record plisql_assoc_array \
	plisql_bulk_collect plisql_forall plisql_package_recursion plisql_formal_length \
	plisql_type_overload plisql_restore_depends plisql_division \
	plisql_definer_names plisql_definer_attack plisql_rights plisql_unchanged \
	plisql_package_rights plisql_package_state plisql_sys_refcursor plisql_ref_cursor plisql_bind_scope \
	plisql_cursor_rowtype plisql_schema_collection plisql_declarations plisql_pipelined plisql_pipelined_expr plisql_pipelined_end plisql_query_no_data plisql_pipelined_package \
	plisql_type_strictness plisql_object_values plisql_object_refs plisql_rowid plisql_nested_collections plisql_element_target \
	plisql_conversion_errors plisql_goto plisql_no_row plisql_default_args \
	plisql_condcomp plisql_current_of plisql_variable_conflict \
	plisql_open_records plisql_record_collections plisql_package_polymorphic \
	plisql_row_type_changes

# where to find ora_gen_keywordlist.pl and subsidiary files
TOOLSDIR = $(top_srcdir)/src/tools
GEN_KEYWORDLIST = $(PERL) -I $(TOOLSDIR) $(TOOLSDIR)/ora_gen_keywordlist.pl
GEN_KEYWORDLIST_DEPS = $(TOOLSDIR)/ora_gen_keywordlist.pl $(TOOLSDIR)/PerfectHash.pm

all: all-lib

# Shared library stuff
include $(top_srcdir)/src/Makefile.shlib


install: all install-lib install-data install-headers

installdirs: installdirs-lib
	$(MKDIR_P) '$(DESTDIR)$(datadir)/extension'
	$(MKDIR_P) '$(DESTDIR)$(includedir_server)'

uninstall: uninstall-lib uninstall-data uninstall-headers

install-data: installdirs
	$(INSTALL_DATA) $(addprefix $(srcdir)/, $(DATA)) '$(DESTDIR)$(datadir)/extension/'

# The plisql.h header file is needed by instrumentation plugins
install-headers: installdirs
	$(INSTALL_DATA) '$(srcdir)/plisql.h' '$(DESTDIR)$(includedir_server)'
	$(INSTALL_DATA) '$(srcdir)/pl_subproc_function.h' '$(DESTDIR)$(includedir_server)'
	$(INSTALL_DATA) '$(srcdir)/pl_package.h' '$(DESTDIR)$(includedir_server)'
	$(INSTALL_DATA) '$(srcdir)/pl_autonomous.h' '$(DESTDIR)$(includedir_server)'

uninstall-data:
	rm -f $(addprefix '$(DESTDIR)$(datadir)/extension'/, $(notdir $(DATA)))

uninstall-headers:
	rm -f '$(DESTDIR)$(includedir_server)/plisql.h'
	rm -f '$(DESTDIR)$(includedir_server)/pl_subproc_function.h'
	rm -f '$(DESTDIR)$(includedir_server)/pl_package.h'
	rm -f '$(DESTDIR)$(includedir_server)/pl_autonomous.h'

.PHONY: install-data install-headers uninstall-data uninstall-headers


# Force these dependencies to be known even without dependency info built:
pl_gram.o pl_handler.o pl_inline_trigger.o pl_comp.o pl_exec.o pl_funcs.o pl_scanner.o pl_autonomous.o pl_condcomp.o pl_goto.o pl_savepoint.o: plisql.h pl_gram.h plerrcodes.h pl_subproc_function.h pl_package.h pl_autonomous.h
pl_scanner.o: pl_reserved_kwlist_d.h pl_unreserved_kwlist_d.h

# See notes in src/backend/parser/Makefile about the following two rules
pl_gram.h: pl_gram.c
	touch $@

pl_gram.c: BISONFLAGS += -d

# generate plerrcodes.h from src/backend/utils/ora_errcodes.txt
plerrcodes.h: $(top_srcdir)/src/backend/utils/ora_errcodes.txt generate-plerrcodes.pl
	$(PERL) $(srcdir)/generate-plerrcodes.pl $< > $@

# generate keyword headers for the scanner
pl_reserved_kwlist_d.h: pl_reserved_kwlist.h $(GEN_KEYWORDLIST_DEPS)
	$(GEN_KEYWORDLIST) --varname ReservedPLKeywords $<

pl_unreserved_kwlist_d.h: pl_unreserved_kwlist.h $(GEN_KEYWORDLIST_DEPS)
	$(GEN_KEYWORDLIST) --varname UnreservedPLKeywords $<


oracle-check: submake
	$(oracle_regress_check) $(ORACLE_REGRESS_OPTS) $(REGRESS)

oracle-installcheck: submake
	$(oracle_regress_installcheck) $(ORACLE_REGRESS_OPTS) $(REGRESS)

.PHONY: submake
submake:
	$(MAKE) -C $(top_builddir)/src/oracle_test/regress pg_regress$(X)


distprep: pl_gram.h pl_gram.c plerrcodes.h pl_reserved_kwlist_d.h pl_unreserved_kwlist_d.h

# pl_gram.c, pl_gram.h, plerrcodes.h, pl_reserved_kwlist_d.h, and
# pl_unreserved_kwlist_d.h are in the distribution tarball, so they
# are not cleaned here.
clean distclean: clean-lib
	rm -f $(OBJS)
	rm -f $(output_files) $(input_files)
	rm -rf $(oracle_regress_clean_files)

maintainer-clean: distclean
	rm -f pl_gram.c pl_gram.h plerrcodes.h pl_reserved_kwlist_d.h pl_unreserved_kwlist_d.h
