# Copyright (c) 2022-2026, PostgreSQL Global Development Group

pg_dump_common_sources = files(
  'compress_gzip.c',
  'compress_io.c',
  'compress_lz4.c',
  'compress_none.c',
  'compress_zstd.c',
  'connectdb.c',
  'dumputils.c',
  'filter.c',
  'parallel.c',
  'pg_backup_archiver.c',
  'pg_backup_custom.c',
  'pg_backup_db.c',
  'pg_backup_directory.c',
  'pg_backup_null.c',
  'pg_backup_tar.c',
  'pg_backup_utils.c',
)

pg_dump_common = static_library('libpgdump_common',
  pg_dump_common_sources,
  c_pch: pch_postgres_fe_h,
  dependencies: [frontend_code, libpq, lz4, zlib, zstd],
  kwargs: internal_lib_args,
)


pg_dump_sources = files(
  'common.c',
  'pg_dump.c',
  'pg_dump_sort.c',
)

if host_system == 'windows'
  pg_dump_sources += rc_bin_gen.process(win32ver_rc, extra_args: [
    '--NAME', 'pg_dump',
    '--FILEDESC', 'pg_dump - backup one PostgreSQL database',])
endif

pg_dump = executable('pg_dump',
  pg_dump_sources,
  link_with: [pg_dump_common],
  dependencies: [frontend_code, libpq, zlib],
  kwargs: default_bin_args,
)
bin_targets += pg_dump


pg_dumpall_sources = files(
  'pg_dumpall.c',
)

if host_system == 'windows'
  pg_dumpall_sources += rc_bin_gen.process(win32ver_rc, extra_args: [
    '--NAME', 'pg_dumpall',
    '--FILEDESC', 'pg_dumpall - backup PostgreSQL databases'])
endif

pg_dumpall = executable('pg_dumpall',
  pg_dumpall_sources,
  link_with: [pg_dump_common],
  dependencies: [frontend_code, libpq, zlib],
  kwargs: default_bin_args,
)
bin_targets += pg_dumpall


pg_restore_sources = files(
  'pg_restore.c',
)

if host_system == 'windows'
  pg_restore_sources += rc_bin_gen.process(win32ver_rc, extra_args: [
    '--NAME', 'pg_restore',
    '--FILEDESC', 'pg_restore - restore PostgreSQL databases'])
endif

pg_restore = executable('pg_restore',
  pg_restore_sources,
  link_with: [pg_dump_common],
  dependencies: [frontend_code, libpq, zlib],
  kwargs: default_bin_args,
)
bin_targets += pg_restore

pg_dump_test_env = {
  'GZIP_PROGRAM': gzip.found() ? gzip.full_path() : '',
  'TAR': tar.found() ? tar.full_path() : '',
  'LZ4': program_lz4.found() ? program_lz4.full_path() : '',
  'ZSTD': program_zstd.found() ? program_zstd.full_path() : '',
  'with_icu': icu.found() ? 'yes' : 'no',
}

pg_dump_tests = [
  't/001_basic.pl',
  't/002_pg_dump.pl',
  't/003_pg_dump_with_server.pl',
  't/004_pg_dump_parallel.pl',
  't/005_pg_dump_filterfile.pl',
  't/006_pg_dump_compress.pl',
  't/010_dump_connstr.pl',
  't/011_restore.pl',
]

tests += {
  'name': 'pg_dump',
  'sd': meson.current_source_dir(),
  'bd': meson.current_build_dir(),
  'tap': {
    'env': pg_dump_test_env,
    'tests': pg_dump_tests,
  },
}

# Like "make oracle-check", run the same tests on a cluster in Oracle mode, too.
tests += {
  'name': 'pg_dump',
  'sd': meson.current_source_dir(),
  'bd': meson.current_build_dir(),
  'oracle': true,
  'tap': {
    'env': pg_dump_test_env,
    'tests': pg_dump_tests + [
      't/oracle/001_pg_dump_ora_specific.pl',
      't/oracle/002_force_view.pl',
      't/oracle/002_ref_type_dump.pl',
      't/oracle/003_ref_safety.pl',
      't/oracle/003_rowid_index.pl',
      't/oracle/004_rowid_restore.pl',
      't/oracle/005_synonym.pl',
      't/oracle/006_nls_formats.pl',
      't/oracle/006_system_trigger.pl',
      't/oracle/006_trigger.pl',
      't/oracle/007_round_trip.pl',
      't/oracle/008_definer_names.pl',
      't/oracle/009_package_rights.pl',
      't/oracle/010_schema_owner.pl',
      't/oracle/011_system_privileges.pl',
      't/oracle/012_rowid_copy.pl',
      't/oracle/013_scheduler_jobs.pl',
      't/oracle/014_package_functions.pl',
    ],
  },
}

subdir('po', if_found: libintl)
