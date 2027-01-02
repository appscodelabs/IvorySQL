# Copyright (c) 2022-2026, PostgreSQL Global Development Group
# Portions Copyright (c) 2023-2026, IvorySQL Global Development Team

plisql_sources = files(
  'pl_collection.c',
  'pl_collection_runtime.c',
  'pl_colltype.c',
  'pl_comp.c',
  'pl_cursor_rowtype.c',
  'pl_element.c',
  'pl_subtype.c',
  'pl_exec.c',
  'pl_funcs.c',
  'pl_handler.c',
  'pl_inline_trigger.c',
  'pl_lob.c',
  'pl_open_record.c',
  'pl_scanner.c',
  'pl_subproc_function.c',
  'pl_package.c',
  'pl_condcomp.c',
  'pl_goto.c',
  'pl_savepoint.c',
  'pl_exception_type.c',
  'pl_autonomous.c',
)

pl_gram = custom_target('gram',
  input: 'pl_gram.y',
  kwargs: bison_kw,
)
generated_sources += pl_gram.to_list()
plisql_sources += pl_gram

gen_plerrcodes = files('generate-plerrcodes.pl')
pl_errcodes = custom_target('plerrcodes',
  input: ['../../../../src/backend/utils/ora_errcodes.txt'],
  output: ['plerrcodes.h'],
  command: [perl, gen_plerrcodes, '@INPUT0@'],
  capture: true,
)
generated_sources += pl_errcodes
plisql_sources += pl_errcodes

gen_keywordlist = files('../../../../src/tools/ora_gen_keywordlist.pl')
pl_reserved = custom_target('pl_reserved_kwlist',
  input: ['pl_reserved_kwlist.h'],
  output: ['pl_reserved_kwlist_d.h'],
  command: [perl, '-I', '@SOURCE_ROOT@/src/tools', gen_keywordlist, '--output', '@OUTDIR@', '--varname', 'ReservedPLKeywords', '@INPUT@']
)
generated_sources += pl_reserved
plisql_sources += pl_reserved

pl_unreserved = custom_target('pl_unreserved_kwlist',
  input: ['pl_unreserved_kwlist.h'],
  output: ['pl_unreserved_kwlist_d.h'],
  command: [perl, '-I', '@SOURCE_ROOT@/src/tools', gen_keywordlist, '--output', '@OUTDIR@', '--varname', 'UnreservedPLKeywords', '@INPUT@']
)
generated_sources += pl_unreserved
plisql_sources += pl_unreserved

if host_system == 'windows'
  plisql_sources += rc_lib_gen.process(win32ver_rc, extra_args: [
    '--NAME', 'plisql',
    '--FILEDESC', 'PL/iSQL - procedural language',])
endif

plisql = shared_module('plisql',
  plisql_sources,
  c_pch: pch_postgres_h,
  include_directories: include_directories('.'),
  link_with: ora_scanner,
  kwargs: pg_mod_args,
)
pl_targets += plisql

install_data(
  'plisql.control',
  'plisql--1.0.sql',
  install_dir: dir_data_extension,
)

install_headers(
  'plisql.h',
  install_dir: dir_include_server
)

tests += {
  'name': 'plisql',
  'sd': meson.current_source_dir(),
  'bd': meson.current_build_dir(),
  'oracle': true,
  'regress': {
    'sql': [
      'plisql_array',
      'plisql_call',
      'plisql_control',
      'plisql_copy',
      'plisql_domain',
      'plisql_record',
      'plisql_cache',
      'plisql_simple',
      'plisql_transaction',
      'plisql_savepoint',
      'plisql_declared_case',
      'plisql_savepoint_outer',
      'plisql_commit_cursors',
      'plisql_commit_in_transaction',
      'plisql_commit_functions',
      'plisql_ddl_commit',
      'plisql_trap',
      'plisql_trigger',
      'plisql_varprops',
      'plisql_nested_subproc',
      'plisql_nested_subproc2',
      'plisql_out_parameter',
      'plisql_type_rowtype',
      'plisql_exception',
      'plisql_select_into',
      'plisql_for_loop_implicit',
      'plisql_autonomous',
      'plisql_caller_mode',
      'plisql_sqlcode',
      'plisql_error_stack',
      'plisql_deterministic',
      'plisql_bugs',
      'plisql_rownum',
      'plisql_package_type_record',
      'plisql_execute_immediate',
      'plisql_package_type_table',
      'plisql_composite_constructor',
      'plisql_collection_ops',
      'plisql_collection_record',
      'plisql_assoc_array',
      'plisql_bulk_collect',
      'plisql_forall',
      'plisql_package_recursion',
      'plisql_formal_length',
      'plisql_type_overload',
      'plisql_restore_depends',
      'plisql_division',
      'plisql_definer_names',
      'plisql_definer_attack',
      'plisql_rights',
      'plisql_unchanged',
      'plisql_statement_rollback',
      'plisql_error_kept_rows',
      'plisql_package_rights',
      'plisql_package_state',
      'plisql_sys_refcursor',
      'plisql_ref_cursor',
      'plisql_bind_scope',
      'plisql_cursor_rowtype',
      'plisql_schema_collection',
      'plisql_declarations',
      'plisql_pipelined',
      'plisql_pipelined_expr',
      'plisql_pipelined_end',
      'plisql_query_no_data',
      'plisql_pipelined_package',
      'plisql_type_strictness',
      'plisql_object_values',
      'plisql_object_refs',
      'plisql_rowid',
      'plisql_nested_collections',
      'plisql_element_target',
      'plisql_conversion_errors',
      'plisql_goto',
      'plisql_no_row',
      'plisql_default_args',
      'plisql_condcomp',
      'plisql_current_of',
      'plisql_variable_conflict',
      'plisql_record_collections',
      'plisql_row_type_changes',
      'plisql_open_records',
      'plisql_package_polymorphic',
    ],
    # these tests run with the types that users have by default
    'regress_args': ['--integer-types=oracle'],
  },
}

subdir('po', if_found: libintl)
