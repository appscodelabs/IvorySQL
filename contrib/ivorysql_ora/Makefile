# contrib/ivorysql_ora/Makefile

MODULE_big = ivorysql_ora

OBJS = \
	$(WIN32RES) \
	src/ivorysql_ora.o \
	src/guc/guc.o	\
	src/datatype/oracharchar.o \
	src/datatype/oracharbyte.o \
	src/datatype/oravarcharchar.o \
	src/datatype/oravarcharbyte.o \
	src/datatype/oradate.o \
	src/datatype/oratimestamp.o \
	src/datatype/oratimestamptz.o \
	src/datatype/oratimestampltz.o \
	src/datatype/yminterval.o \
	src/datatype/dsinterval.o \
	src/datatype/compatible_oracle_precedence.o \
	src/datatype/common_datatypes.o \
	src/datatype/number.o \
	src/datatype/raw_long.o \
	src/datatype/binary_float.o \
	src/datatype/binary_double.o \
	src/builtin_functions/character_datatype_functions.o \
	src/builtin_functions/datetime_datatype_functions.o \
	src/builtin_functions/numeric_datatype_functions.o \
	src/builtin_functions/number_math_functions.o \
	src/builtin_functions/misc_functions.o \
	src/builtin_functions/nls_locale_data.o \
	src/builtin_functions/sys_context.o \
	src/builtin_functions/ora_system_event.o \
	src/builtin_functions/conversion_functions.o \
	src/builtin_functions/nls_letters.o \
	src/builtin_functions/nls_regexp.o \
	src/builtin_functions/nls_sort.o \
	src/builtin_functions/nls_uca.o \
	src/builtin_functions/aggregate_functions.o \
	src/builtin_packages/utl_raw/utl_raw.o \
	src/builtin_packages/dbms_output/dbms_output.o \
	src/builtin_packages/utl_file/utl_file.o \
	src/merge/ora_merge.o \
	src/sysview/sysview_functions.o \
	src/xml_functions/ora_xml_functions.o \
	src/builtin_packages/dbms_utility/dbms_utility.o \
	src/builtin_packages/dbms_lock/dbms_lock.o \
	src/builtin_packages/utl_encode/utl_encode.o \
	src/builtin_packages/utl_url/utl_url.o \
	src/builtin_packages/dbms_session/dbms_session.o \
	src/builtin_packages/dbms_application_info/dbms_application_info.o \
	src/builtin_packages/dbms_transaction/dbms_transaction.o \
	src/builtin_packages/dbms_random/dbms_random.o \
	src/builtin_packages/utl_match/utl_match.o \
	src/builtin_packages/dbms_scheduler/dbms_scheduler.o \
	src/builtin_packages/dbms_scheduler/scheduler_calendar.o \
	src/builtin_packages/dbms_scheduler/scheduler_launcher.o \
	src/builtin_packages/dbms_scheduler/scheduler_worker.o \
	src/builtin_packages/dbms_lob/dbms_lob.o \
	src/builtin_packages/dbms_assert/dbms_assert.o

EXTENSION = ivorysql_ora

# SQL(s) which need to be generated only if which is specified here.
DATA_built = ivorysql_ora--1.0.sql ivorysql_ora--1.0--1.1.sql ivorysql_ora--1.1--1.2.sql

install: install-data

uninstall: uninstall-data

clean: cleansql

EXTRA_CLEAN = src/builtin_functions/nls_han_table.h

# SQL(s) merge using perl
ivorysql_ora--1.1--1.2.sql: src/datatype/datatype--1.1--1.2.sql \
	src/builtin_functions/builtin_functions--1.1--1.2.sql \
	src/builtin_functions/system_events--1.1--1.2.sql \
	src/datatype/collection_types--1.1--1.2.sql \
	src/sysview/sysview--1.1--1.2.sql \
	src/sysview/dictionary--1.1--1.2.sql \
	src/builtin_packages/dbms_output/dbms_output--1.1--1.2.sql \
	src/builtin_packages/dbms_utility/dbms_utility--1.1--1.2.sql \
	src/builtin_packages/dbms_lock/dbms_lock--1.1--1.2.sql \
	src/builtin_packages/utl_encode/utl_encode--1.1--1.2.sql \
	src/builtin_packages/dbms_session/dbms_session--1.1--1.2.sql \
	src/builtin_packages/dbms_application_info/dbms_application_info--1.1--1.2.sql \
	src/builtin_packages/dbms_lob/dbms_lob--1.1--1.2.sql \
	src/xml_functions/xml_functions--1.1--1.2.sql \
	src/builtin_packages/utl_raw/utl_raw--1.1--1.2.sql \
	src/builtin_packages/dbms_db_version/dbms_db_version--1.1--1.2.sql \
	src/builtin_packages/dbms_assert/dbms_assert--1.1--1.2.sql \
	src/builtin_packages/utl_ref/utl_ref--1.1--1.2.sql \
	src/builtin_packages/dbms_scheduler/dbms_scheduler--1.1--1.2.sql \
	src/sysview/view_security--1.1--1.2.sql \
	src/builtin_packages/package_privileges--1.1--1.2.sql

$(DATA_built): gensql.pl
	$(PERL) $< gcc_build $(patsubst ivorysql_ora--%.sql, %,$@)

# Preload the compatible oracle misc sql script
install-data: installdirs
	$(INSTALL_DATA) $(srcdir)/preload_ora_misc.sql '$(DESTDIR)$(datadir)/preload_ora_misc.sql'

uninstall-data:
	rm -f '$(DESTDIR)$(datadir)/preload_ora_misc.sql'

.PHONY: install-data uninstall-data cleansql

# Clean the generated SQL(s).
cleansql:
	rm -f $(DATA_built)

# REGRESS_OPTS mainly used for installcheck or debug.
#REGRESS_OPTS = --port=1521
# These tests run with the types that users have by default.
ORACLE_REGRESS_OPTS = --integer-types=oracle
# The utl_url regression tests exercise multibyte input and charset
# conversions, so pin the test database to UTF8 instead of relying on
# whatever encoding initdb derives from the invoking environment's locale.
ENCODING = UTF8

ORA_REGRESS = \
	ora_character \
	ora_datetime \
	ora_exact_text \
	ora_interval \
	ora_interval_extract \
	ora_number \
	ora_number_output \
	ora_operand_types \
	ora_number_functions \
	ora_division \
	ora_function_results \
	ora_expression_lengths \
	ora_statement_time \
	ora_to_number_hex \
	ora_binary_float \
	ora_binary_double \
	ora_nanvl \
	ora_binary_float_format \
	ora_raw_long \
	ora_raw_hex \
	ora_conversion_functions \
	nls_sort \
	nls_sort_char \
	nls_comp \
	nls_comp_char \
	nls_comp_groups \
	nls_regexp \
	nls_sort_languages \
	nls_sort_multilingual \
	nls_sort_ideographs \
	ora_character_datatype_functions \
	ora_regexp_like \
	ora_regexp_instr \
	ora_replace \
	ora_minmax \
	ora_substr \
	ora_datetime_datatype_functions \
	ora_year_bc \
	ora_misc_functions \
	ora_vsize \
	ora_merge \
	datatype_and_func_bugs \
	ora_sysview \
	ora_view_security \
	ora_dictionary \
	ora_arguments \
	ora_like_operator \
	ora_like_char \
	ora_char_blanks \
	ora_like_bigint \
	ora_xml_functions \
	ora_xml_documents \
	ora_json_text ora_json_dates \
	dbms_utility \
	ora_name_resolve \
	ora_driver_views \
	dbms_utility_more \
	ora_dbms_output \
	ora_sys_collections \
	ora_ascii \
	ora_chr \
	ora_stragg \
	dbms_lock \
	utl_file \
	utl_file_putf \
	utl_raw \
	utl_encode \
	utl_url \
	dbms_session \
	dbms_application_info \
	dbms_transaction \
	dbms_random \
	utl_match \
	dbms_scheduler \
	dbms_lob \
	dbms_assert \
	utl_ref \
	ora_lob_types \
	ora_xml_methods \
	dbms_lob_table \
	dbms_lob_reference \
	dbms_lob_objects \
	alter_session \
	client_login \
	ora_context \
	nls_german_french \
	nls_locales \
	nls_calendars \
	nls_names \
	to_date_fields \
	ora_timestamp_digits \
	ora_timestamptz_zone \
	ora_timestamptz_catalog \
	ora_number_text \
	ora_number_parallel \
	ora_driver_sql \
	ora_float_type \
	ora_package_search_path \
	dbms_db_version

# for a test with CREATE EXTENSION
EXTRA_INSTALL = contrib/tablefunc contrib/postgres_fdw contrib/pgrowlocks contrib/dblink

TAP_TESTS = 1

# Include path for plisql.h (needed by dbms_utility)
PG_CPPFLAGS += -I$(top_srcdir)/src/pl/plisql/src
# and for nls_han_table.h in a build outside the source tree
PG_CPPFLAGS += -Isrc/builtin_functions

ifdef USE_PGXS
PG_CONFIG = pg_config
PGXS := $(shell $(PG_CONFIG) --pgxs)
include $(PGXS)
else
subdir = contrib/ivorysql_ora
top_builddir = ../..
include $(top_builddir)/src/Makefile.global
include $(top_srcdir)/contrib/contrib-global.mk
endif

# The orders of ideographs for NLS_SORT
NLS_HAN_FILES = $(addprefix $(srcdir)/src/builtin_functions/nls_han_, \
	radical.txt stroke.txt pinyin.txt japanese.txt korean.txt)

src/builtin_functions/nls_uca.o src/builtin_functions/nls_uca.bc: src/builtin_functions/nls_han_table.h

src/builtin_functions/nls_han_table.h: src/builtin_functions/generate-nls_han_table.pl $(NLS_HAN_FILES)
	@$(MKDIR_P) $(@D)
	$(PERL) $< $@ $(NLS_HAN_FILES)

ifeq ($(with_libxml),yes)
SHLIB_LINK += -lxml2
endif

