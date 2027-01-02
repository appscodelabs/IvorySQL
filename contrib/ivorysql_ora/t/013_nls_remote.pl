# Copyright (c) 2026-2027, IvorySQL Global Development Team

# Dates and numbers that postgres_fdw, dblink and logical replication exchange
# must not change, whatever the NLS settings of both servers are.

use strict;
use warnings FATAL => 'all';

use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my %ora = (connect_to_oraport => 1);

# A date in all of these is another date, or none, in the others
my $near_settings = q{NLS_TERRITORY = FRANCE NLS_LANGUAGE = FRENCH
	NLS_DATE_FORMAT = 'DD/MM/YYYY' NLS_TIMESTAMP_FORMAT = 'DD/MM/YYYY HH24:MI'
	NLS_TIMESTAMP_TZ_FORMAT = 'DD/MM/YYYY HH24:MI TZR' NLS_NUMERIC_CHARACTERS = ',.'};
my %far_settings = (
	nls_date_format => 'MM/DD/YYYY',
	nls_timestamp_format => 'MM/DD/YYYY HH:MI AM',
	nls_timestamp_tz_format => 'MM/DD/YYYY HH:MI AM',
	nls_numeric_characters => '. ',
	nls_calendar => 'English Hijrah',
	timezone => 'Asia/Kolkata');

my $near = PostgreSQL::Test::Cluster->new('near');
my @locale = ('--encoding', 'UTF8', '--locale', 'C');
$near->init(extra => \@locale);
$near->append_conf('postgresql.conf', "timezone = 'Europe/Berlin'\nmax_prepared_transactions = 5");
$near->start;
my $far = PostgreSQL::Test::Cluster->new('far');
$far->init(allows_streaming => 'logical', extra => \@locale);
$far->start;
$far->safe_psql('postgres', "ALTER DATABASE postgres SET $_ = '$far_settings{$_}'")
  foreach sort keys %far_settings;

my $columns = 'id int PRIMARY KEY, d date, t timestamp, tz timestamp with time zone, lz timestamp with local time zone, n number, v varchar2(50)';
(my $foreign_columns = $columns) =~ s/ PRIMARY KEY//;

# The values, in a way that doesn't depend on the settings
my $show = q{SELECT id || '|' || to_char(d, 'YYYY-MM-DD HH24:MI:SS', 'NLS_CALENDAR=GREGORIAN')
	|| '|' || to_char(t, 'YYYY-MM-DD HH24:MI:SS.FF6', 'NLS_CALENDAR=GREGORIAN')
	|| '|' || to_char(tz AT TIME ZONE 'UTC', 'YYYY-MM-DD HH24:MI:SS.FF6', 'NLS_CALENDAR=GREGORIAN')
	|| '|' || to_char(lz AT TIME ZONE 'UTC', 'YYYY-MM-DD HH24:MI:SS.FF6', 'NLS_CALENDAR=GREGORIAN')
	|| '|' || to_char(n, 'FM990.000') || '|' || v FROM %s ORDER BY id;};
# without the setting, which isn't an argument of a literal
sub row
{
	my ($id) = @_;
	return qq{($id, to_date('2026-03-04 05:06:07', 'YYYY-MM-DD HH24:MI:SS', 'NLS_CALENDAR=GREGORIAN'),
	  to_timestamp('2026-03-04 05:06:07.123456', 'YYYY-MM-DD HH24:MI:SS.FF6', 'NLS_CALENDAR=GREGORIAN'),
	  to_timestamp_tz('2026-07-04 05:06:07.5 +00:00', 'YYYY-MM-DD HH24:MI:SS.FF6 TZH:TZM', 'NLS_CALENDAR=GREGORIAN'),
	  to_timestamp_tz('2026-07-04 05:06:07.5 +00:00', 'YYYY-MM-DD HH24:MI:SS.FF6 TZH:TZM', 'NLS_CALENDAR=GREGORIAN'),
	  12 / 8, 'a')};
}
my $values = '2026-03-04 05:06:07|2026-03-04 05:06:07.123456|2026-07-04 05:06:07.500000|2026-07-04 05:06:07.500000|1.500|a';

$far->safe_psql('postgres', "CREATE TABLE far_t ($columns); INSERT INTO far_t VALUES " . row(1), %ora);
is($far->safe_psql('postgres', sprintf($show, 'far_t'), %ora), "1|$values", 'the far table');

my $host = $far->host;
my $port = $far->port;
my $user = $near->safe_psql('postgres', 'SELECT current_user');

#
# postgres_fdw
#
$near->safe_psql('postgres', qq{
	CREATE EXTENSION postgres_fdw;
	CREATE EXTENSION dblink;
	CREATE SERVER far FOREIGN DATA WRAPPER postgres_fdw OPTIONS (host '$host', port '$port', dbname 'postgres');
	CREATE USER MAPPING FOR CURRENT_USER SERVER far OPTIONS (user '$user');
	CREATE FOREIGN TABLE near_t ($foreign_columns) SERVER far OPTIONS (schema_name 'public', table_name 'far_t');
}, %ora);

sub near_query
{
	my ($query) = @_;
	my ($ret, $stdout, $stderr) = $near->psql('postgres', "ALTER SESSION SET $near_settings;\n$query", %ora);
	return $ret == 0 ? $stdout : $stderr;
}

is(near_query(sprintf($show, 'near_t')), "1|$values", 'values that come back');
is(near_query("INSERT INTO near_t VALUES " . row(2) . ";" . sprintf($show, 'near_t')),
	"1|$values\n2|$values", 'INSERT');
is($far->safe_psql('postgres', sprintf($show, 'far_t'), %ora), "1|$values\n2|$values", 'the far table after it');
is(near_query("SELECT d, n FROM near_t WHERE id = 1;"), '04/03/2026|1.5', 'the session has its formats');
is(near_query(q{SELECT count(*) FROM near_t WHERE d > DATE '2026-03-04' AND t < TIMESTAMP '2026-03-05 00:00:00'
	AND tz = TIMESTAMP '2026-07-04 05:06:07.5 UTC' AND lz = TIMESTAMP '2026-07-04 05:06:07.5 UTC' AND n = '1,5';}),
	2, 'constants');
is(near_query(q{
	DECLARE
	  x date := '04/03/2026';
	  c number;
	BEGIN
	  SELECT count(*) INTO c FROM near_t WHERE d BETWEEN x AND x + 1;
	  RAISE INFO '% %', x, c;
	END;
	/
	SELECT 1;}), 1, 'PL/iSQL');
is(near_query(q{
	UPDATE near_t SET d = '05/04/2026', t = '05/04/2026 06:07' WHERE id = 2 RETURNING d, t;
	UPDATE near_t SET d = d + 1 - 1 WHERE id = 2 RETURNING d;
	UPDATE near_t SET tz = (SELECT max(tz) FROM near_t), v = v || 'b' WHERE id = 2 AND v || d = 'a05/04/2026' RETURNING v || d;
	DELETE FROM near_t WHERE id = 2 RETURNING d;}),
	"05/04/2026|05/04/2026 06:07\n05/04/2026\nab05/04/2026\n05/04/2026", 'UPDATE and DELETE with RETURNING');
is(near_query(q{
	BEGIN;
	COPY near_t FROM stdin;
5	06/05/2026	06/05/2026 07:08	06/05/2026 07:08 UTC	06/05/2026 07:08	2.5	c
\.
	COPY (SELECT d, t, lz, n FROM near_t WHERE id = 5) TO stdout;
	COMMIT;
	DELETE FROM near_t WHERE id = 5;}),
	"06/05/2026\t06/05/2026 07:08\t06/05/2026 07:08\t2.5", 'COPY');
is(near_query(q{
	SELECT count(*) FROM near_t a JOIN near_t b ON a.d = b.d JOIN (SELECT DATE '2026-03-04' AS x FROM dual) c ON a.d > c.x;
	ANALYZE near_t;
	SELECT most_common_vals || '' || histogram_bounds FROM pg_stats WHERE tablename = 'near_t' AND attname = 'd';
	INSERT INTO near_t SELECT id + 10, d + id, t, tz, lz, n, v FROM near_t CONNECT BY level < 1;
	INSERT INTO near_t (id, d) SELECT level + 20, DATE '2026-01-01' + level FROM dual CONNECT BY level <= 20;
	ANALYZE near_t;
	SELECT array_length(histogram_bounds::text::varchar2[], 1) > 10 FROM pg_stats WHERE tablename = 'near_t' AND attname = 'd';}),
	"1\n\nt", 'joins and ANALYZE');

# The calendar of the session, and its time zone
is( near_query(q{
	-- this changes the format
	ALTER SESSION SET NLS_CALENDAR = Persian;
	ALTER SESSION SET NLS_DATE_FORMAT = 'DD/MM/YYYY' TIME_ZONE = 'America/New_York';
	SELECT d, lz FROM near_t WHERE id = 1;
	INSERT INTO near_t (id, d, lz) VALUES (3, '13/12/1404', '13/12/1404 00:06');
	SELECT d, lz FROM near_t WHERE id = 3;
	DELETE FROM near_t WHERE id = 3;}),
	"13/12/1404|13/04/1405 01:06\n13/12/1404|13/12/1404 00:06", 'another calendar');

# A year BC
is( near_query(q{
	INSERT INTO near_t (id, d, t) VALUES (3, to_date('-0043-03-15', 'SYYYY-MM-DD'), to_timestamp('-0043-03-15', 'SYYYY-MM-DD'));
	SELECT to_char(d, 'YYYY BC'), to_char(t, 'SYYYY') FROM near_t WHERE id = 3;
	DELETE FROM near_t WHERE id = 3;}), "0043 BC|-0043", 'a year BC');
is($far->safe_psql('postgres', 'SELECT count(*) FROM far_t WHERE id = 3'), 0, 'no row left');

# Arrays and domains of these types.  The check of a domain has the formats of the
# session, also for a value that comes from the far server.
$far->safe_psql('postgres', q{
	CREATE DOMAIN day AS date CHECK (value > to_date('2000-01-01', 'YYYY-MM-DD', 'NLS_CALENDAR=GREGORIAN'));
	CREATE TABLE far_a (a date[], b day);}, %ora);
is( near_query(q{
	CREATE DOMAIN day AS date CHECK (value > to_date('2000-01-01', 'YYYY-MM-DD'));
	CREATE FUNCTION is_slashed(d date) RETURN boolean IS
	BEGIN
	  RETURN to_char(d) LIKE '__/__/____' AND d || '' LIKE '__/__/____' AND d > '01/02/2000';
	END;
	/
	CREATE DOMAIN slashed_day AS date CHECK (is_slashed(value));
	CREATE FOREIGN TABLE far_a (a date[], b day) SERVER far OPTIONS (schema_name 'public');
	INSERT INTO far_a VALUES (ARRAY[DATE '2026-02-01', DATE '2026-03-04'], '05/04/2026');
	SELECT * FROM far_a WHERE b = '05/04/2026';
	CREATE FOREIGN TABLE far_s (a date[], b slashed_day) SERVER far OPTIONS (schema_name 'public', table_name 'far_a');
	SELECT b, a FROM far_s;}),
	"{01/02/2026,04/03/2026}|05/04/2026\n05/04/2026|{01/02/2026,04/03/2026}", 'array and domain');

# Conditions and sorting that the far server does.  Its sort is another one.
$far->safe_psql('postgres', "ALTER DATABASE postgres SET nls_sort = 'FRENCH'");
$near->safe_psql('postgres', "ALTER SERVER far OPTIONS (ADD extensions 'ivorysql_ora')");
like( near_query(q{
	EXPLAIN (VERBOSE, COSTS OFF) SELECT id FROM near_t
	  WHERE d = DATE '2026-03-04' + 1 AND tz > TIMESTAMP '2026-07-04 05:06:07.5 UTC' AND n = '1,5' ORDER BY v;}),
	qr/Remote SQL: .*'2026-07-04 05:06:07.500000\+00:00 UTC'.*'2026-03-05 00:00:00'.*'1\.5'/, 'the far server gets these conditions');
is( near_query(q{
	INSERT INTO near_t (id, d, n, v) VALUES (4, '05/04/2026', '4,5', 'B');
	SELECT id FROM near_t WHERE d = '05/04/2026' AND n = '4,5';
	SELECT id FROM near_t WHERE v || n = 'B4,5';
	SELECT id FROM near_t WHERE v || d = 'B05/04/2026';
	SELECT id FROM near_t WHERE to_char(d, 'fmMonth', 'NLS_DATE_LANGUAGE=ENGLISH') = 'April';
	SELECT string_agg(v, '' ORDER BY v) FROM near_t WHERE id IN (1, 4);
	SELECT v FROM near_t WHERE id IN (1, 4) ORDER BY v;
	ALTER SESSION SET NLS_SORT = BINARY;
	SELECT v FROM near_t WHERE id IN (1, 4) ORDER BY v;
	SELECT max(v) FROM near_t WHERE id IN (1, 4);
	SELECT max(v) FROM near_t WHERE n = CAST(id + 0.5 AS NUMBER(5,1));
	DELETE FROM near_t WHERE id = 4;}),
	"4\n4\n4\n4\naB\na\nB\nB\na\na\na", 'conditions and sorting');

# Statistics that are not sampled but copied
$far->safe_psql('postgres', 'ANALYZE far_t');
is(near_query(q{
	ALTER FOREIGN TABLE near_t OPTIONS (ADD import_stats 'true');
	ANALYZE near_t;
	SELECT histogram_bounds FROM pg_stats WHERE tablename = 'near_t' AND attname = 'd';}),
	near_query(q{
	ALTER FOREIGN TABLE near_t OPTIONS (DROP import_stats);
	ANALYZE near_t;
	SELECT histogram_bounds FROM pg_stats WHERE tablename = 'near_t' AND attname = 'd';}),
	'copied statistics');

# Defaults
$far->safe_psql('postgres', q{
	ALTER SESSION SET NLS_CALENDAR = GREGORIAN NLS_DATE_FORMAT = 'YYYY-MM-DD HH24:MI:SS';
	CREATE SCHEMA defaults;
	CREATE TABLE defaults.far_d (id int, d date DEFAULT '2026-03-04 05:06:07', t timestamp DEFAULT TIMESTAMP '2026-03-04 05:06:07.5',
	  n number DEFAULT '1.5', v varchar2(20) DEFAULT 'x');}, %ora);
is(near_query(q{
	IMPORT FOREIGN SCHEMA defaults FROM SERVER far INTO public OPTIONS (import_default 'true');
	INSERT INTO far_d (id) VALUES (1);
	SELECT to_char(d, 'YYYY-MM-DD HH24:MI:SS'), to_char(t, 'YYYY-MM-DD HH24:MI:SS.FF2'), n, v FROM far_d;}),
	'2026-03-04 05:06:07|2026-03-04 05:06:07.50|1.5|x', 'IMPORT FOREIGN SCHEMA with defaults');

#
# dblink
#
my $conninfo = "host=$host port=$port dbname=postgres user=$user";
my $dblink = sub {
	my ($far_query, $type) = @_;
	return near_query(sprintf($show, qq{(SELECT * FROM dblink('$conninfo', '$far_query') AS x($foreign_columns)) y}));
};
like(&$dblink('SELECT id, d, t, tz, lz, n, v FROM far_t WHERE id = 1'),
	qr/without their time zone/, 'dblink with a format that lacks the time zone');
$far->safe_psql('postgres', "ALTER DATABASE postgres SET nls_timestamp_tz_format = 'MM/DD/YYYY HH:MI AM TZR'");
is(&$dblink('SELECT id, d, t, tz, lz, n, v FROM far_t WHERE id = 1'),
	'1|2026-03-04 00:00:00|2026-03-04 05:06:00.000000|2026-07-04 05:06:00.000000|2026-07-04 05:06:00.000000|1.500|a',
	'dblink with the formats of the far server');
is( near_query(
		"SELECT dblink_connect('c', '$conninfo');" .
		  q{SELECT dblink_exec('c', 'SET nls_calendar = Persian');
		SELECT dblink_exec('c', 'SET nls_date_format = ''YYYYMMDD HH24MISS''');
		SELECT dblink_exec('c', 'SET nls_timestamp_format = ''SS:MI:HH24 DD Month YYYY''');
		SELECT dblink_exec('c', 'SET nls_timestamp_tz_format = ''TZH:TZM SS MI HH24 DD MM YYYY''');} .
		  sprintf($show, "(SELECT * FROM dblink('c', 'SELECT id, d, t, tz, lz, n, v FROM far_t WHERE id = 1') AS x($foreign_columns)) y")),
	"OK\nSET\nSET\nSET\nSET\n1|2026-03-04 05:06:07|2026-03-04 05:06:07.000000|2026-07-04 05:06:07.000000|2026-07-04 05:06:07.000000|1.500|a",
	'dblink after a change of the formats');

# Time zones of values, also in the hour that exists twice
$far->safe_psql('postgres', q{
	ALTER DATABASE postgres RESET nls_timestamp_tz_format;
	ALTER DATABASE postgres RESET nls_calendar;});
$far->safe_psql('postgres', q{
	CREATE TABLE far_zones (id int PRIMARY KEY, z timestamp with time zone);
	INSERT INTO far_zones VALUES (1, TIMESTAMP '2026-10-25 02:30:00 Europe/Berlin CEST'),
	  (2, TIMESTAMP '2026-10-25 02:30:00 Europe/Berlin CET'),
	  (3, TIMESTAMP '2026-10-25 02:30:00 -08:00'),
	  (4, TIMESTAMP '-0044-03-15 12:00:00 Europe/Rome');}, %ora);
my $zones = q{SELECT id, to_char(z, 'SYYYY-MM-DD HH24:MI TZH:TZM TZR TZD', 'NLS_CALENDAR=GREGORIAN') FROM %s ORDER BY id;};
my $expected_zones = "1| 2026-10-25 02:30 +02:00 EUROPE/BERLIN CEST\n2| 2026-10-25 02:30 +01:00 EUROPE/BERLIN CET\n"
  . "3| 2026-10-25 02:30 -08:00 -08:00 \n4|-0044-03-15 12:00 +00:49 EUROPE/ROME LMT";
is($far->safe_psql('postgres', sprintf($zones, 'far_zones'), %ora), $expected_zones, 'time zones on the far server');
$near->safe_psql('postgres', q{
	CREATE FOREIGN TABLE near_zones (id int, z timestamp with time zone) SERVER far
	  OPTIONS (schema_name 'public', table_name 'far_zones');}, %ora);
is(near_query(sprintf($zones, 'near_zones')), $expected_zones, 'time zones with postgres_fdw');
is(near_query("UPDATE near_zones SET z = z; " . sprintf($zones, 'near_zones')),
	$expected_zones, 'time zones sent with postgres_fdw');
is(near_query(sprintf($zones, "dblink('$conninfo', 'SELECT * FROM far_zones') AS x(id int, z timestamp with time zone)")),
	$expected_zones, 'time zones with dblink');
is(near_query("SELECT dblink_connect('z', '$conninfo');" .
		sprintf($zones, "dblink('z', 'SELECT * FROM far_zones') AS x(id int, z timestamp with time zone)")),
	"OK\n$expected_zones", 'time zones with a connection of dblink');

#
# A server in PostgreSQL mode
#
my $pg = PostgreSQL::Test::Cluster->new('pg');
$pg->init(extra => [ '-m', 'pg' ]);
$pg->start;
$pg->safe_psql('postgres', q{
	ALTER DATABASE postgres SET timezone = 'Asia/Kolkata';
	CREATE TABLE far_t (id int, d timestamp(0), t timestamp, tz timestamptz, lz timestamptz, n numeric, v text);
	INSERT INTO far_t VALUES (1, '2026-03-04 05:06:07', '2026-03-04 05:06:07.123456',
	  '2026-07-04 05:06:07.5+00', '2026-07-04 05:06:07.5+00', 1.5, 'a');});
my $pg_host = $pg->host;
my $pg_port = $pg->port;
$near->safe_psql('postgres', qq{
	CREATE SERVER pg FOREIGN DATA WRAPPER postgres_fdw
	  OPTIONS (host '$pg_host', port '$pg_port', dbname 'postgres');
	CREATE USER MAPPING FOR CURRENT_USER SERVER pg OPTIONS (user '$user');
	CREATE FOREIGN TABLE pg_t ($foreign_columns) SERVER pg OPTIONS (schema_name 'public', table_name 'far_t');
}, %ora);
is(near_query("INSERT INTO pg_t VALUES " . row(2) . ";" . sprintf($show, 'pg_t')),
	"1|$values\n2|$values", 'values of a server in PostgreSQL mode');
is($pg->safe_psql('postgres', q{SELECT count(*) FROM far_t a, far_t b WHERE a.id = 1 AND b.id = 2
	AND (a.d, a.t, a.tz, a.lz, a.n, a.v) = (b.d, b.t, b.tz, b.lz, b.n, b.v)}), 1, 'the table there');
is(near_query(q{
	UPDATE pg_t SET d = DATE '-0043-03-15' WHERE id = 2;
	SELECT to_char(d, 'YYYY BC') FROM pg_t WHERE id = 2;
	DELETE FROM pg_t WHERE id = 2;}), '0043 BC', 'a year BC');
# That server doesn't have the types of Oracle, so it gets values without them
$near->safe_psql('postgres', q{
	CREATE FOREIGN TABLE pg_i (id INTEGER, n NUMBER, v VARCHAR2(20), d DATE) SERVER pg OPTIONS (schema_name 'public', table_name 'far_t');
}, %ora);
is(near_query(q{
	INSERT INTO pg_i VALUES (5, '2,5', 'b', '05/04/2026');
	UPDATE pg_i SET id = 6 WHERE v = 'b';
	UPDATE pg_i SET n = '3,5' WHERE id = 6;
	UPDATE pg_i SET n = n + 1, v = 'c', d = '06/04/2026' WHERE id IN (6, 7);
	SELECT id, n, v, d FROM pg_i WHERE id = 6 AND n = '4,5' AND v = 'c' AND d = '06/04/2026';
	SELECT COUNT(n), MAX(id), SUM(n) FROM pg_i WHERE id > 1;
	DELETE FROM pg_i WHERE id = 6 RETURNING id;
	BEGIN;
	UPDATE pg_i SET id = 7, n = 8 RETURNING id, n;
	UPDATE pg_i SET id = NULL, v = 'x', d = DATE '2026-03-05' RETURNING v, d;
	SELECT COUNT(*) FROM pg_i WHERE id IS NULL;
	ROLLBACK;}),
	"6|4.5|c|06/04/2026\n1|6|4.5\n6\n7|8\nx|05/03/2026\n1", 'INTEGER and NUMBER for a server in PostgreSQL mode');
is(near_query(sprintf($show, "(SELECT * FROM dblink('host=$pg_host port=$pg_port dbname=postgres user=$user', 'SELECT * FROM far_t') AS x($foreign_columns)) y")),
	"1|$values", 'dblink to PostgreSQL mode');
$near->safe_psql('postgres', 'DROP SERVER pg CASCADE');
$pg->stop;

#
# Logical replication
#
$near->safe_psql('postgres', qq{
	ALTER DATABASE postgres SET nls_date_format = 'DD/MM/YYYY';
	ALTER DATABASE postgres SET nls_timestamp_format = 'DD/MM/YYYY HH24:MI';
	ALTER DATABASE postgres SET nls_timestamp_tz_format = 'DD/MM/YYYY HH24:MI TZR';
	ALTER DATABASE postgres SET nls_numeric_characters = ',.';
	CREATE TABLE far_t ($columns);
	CREATE TABLE far_zones (id int PRIMARY KEY, z timestamp with time zone);
	CREATE DOMAIN checked_day AS date
	  CHECK (to_char(value) LIKE '__/__/____' AND value || '' LIKE '__/__/____');
	ALTER TABLE far_t ALTER COLUMN d TYPE checked_day;
	CREATE TABLE log (s varchar2(50));}, %ora);
# a trigger has the formats of the database
$near->safe_psql('postgres', q{
	CREATE OR REPLACE TRIGGER far_t_log BEFORE INSERT ON far_t FOR EACH ROW
	DECLARE
	  x date := '31/12/2025';
	BEGIN
	  INSERT INTO public.log VALUES (:new.id || ' ' || :new.d || ' ' || x);
	END;
	/
	ALTER TABLE far_t ENABLE ALWAYS TRIGGER far_t_log;}, %ora);
$far->safe_psql('postgres', 'DELETE FROM far_t WHERE id > 1; CREATE PUBLICATION pub FOR TABLE far_t, far_zones');
$near->safe_psql('postgres', "CREATE SUBSCRIPTION sub CONNECTION '$conninfo' PUBLICATION pub");
$near->wait_for_subscription_sync($far, 'sub');
is($near->safe_psql('postgres', sprintf($show, 'public.far_t'), %ora), "1|$values", 'the first copy');
$far->safe_psql('postgres', 'INSERT INTO far_t VALUES ' . row(2) . q{;
	UPDATE far_t SET d = d + 1 WHERE id = 1;}, %ora);
$far->wait_for_catchup('sub');
(my $changed = $values) =~ s/^2026-03-04/2026-03-05/;
is($near->safe_psql('postgres', sprintf($show, 'public.far_t'), %ora), "1|$changed\n2|$values", 'changes');
is($near->safe_psql('postgres', sprintf($zones, 'public.far_zones'), %ora), $expected_zones,
	'time zones in the first copy');
$far->safe_psql('postgres', 'DELETE FROM far_zones WHERE id > 1; INSERT INTO far_zones SELECT id + 1, z FROM far_zones;
	INSERT INTO far_zones SELECT 3, z + 0 * INTERVAL \'1\' DAY FROM far_zones WHERE id = 1;', %ora);
$far->wait_for_catchup('sub');
is($near->safe_psql('postgres', sprintf($zones, 'public.far_zones'), %ora),
	join("\n", map { "$_| 2026-10-25 02:30 +02:00 EUROPE/BERLIN CEST" } 1 .. 3), 'time zones in changes');
is($near->safe_psql('postgres', 'SELECT s FROM public.log ORDER BY s', %ora),
	"1 04/03/2026 31/12/2025\n2 04/03/2026 31/12/2025", 'a trigger on the subscriber');
$near->safe_psql('postgres', 'DROP SUBSCRIPTION sub');

$near->stop;
$far->stop;
done_testing();
