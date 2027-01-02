# Copyright (c) 2027, IvorySQL Global Development Team

# References to LOBs of tables as parameters of anonymous blocks: a client can
# pass one that it got, and gets one for each LOB that the block returns.  This
# speaks the protocol itself, as the type of a parameter also has its direction.

use strict;
use warnings FATAL => 'all';

use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

use constant OUT => 0x40000000;
use constant INOUT => 0x60000000;
use constant ZERO => '00' x 64;
use constant SAME => 'ff' x 64;

my $node = PostgreSQL::Test::Cluster->new('block_lobs');
$node->init(auth_extra =>
	  [ '--create-role' => 'regress_a,regress_b,regress_user,regress_other' ]);
$node->start;

if (!$PostgreSQL::Test::Utils::use_unix_sockets)
{
	$node->stop;
	plan skip_all => 'this needs Unix-domain sockets';
}

sub send_message
{
	my ($sock, $type, $body) = @_;
	$sock->syswrite($type . pack('N', 4 + length($body)) . $body);
}

# Read messages up to ReadyForQuery: the names of the columns, the values of the
# last row, and the error
sub receive
{
	my ($sock) = @_;
	my %result = (names => '', row => []);

	while (1)
	{
		my ($header, $body) = ('', '');
		while (length($header) < 5)
		{
			$sock->sysread($header, 5 - length($header), length($header))
			  or die "connection lost";
		}
		my ($type, $len) = unpack('a N', $header);
		while (length($body) < $len - 4)
		{
			$sock->sysread($body, $len - 4 - length($body), length($body))
			  or die "connection lost";
		}
		if ($type eq 'T')
		{
			my ($n, $rest) = unpack('n a*', $body);
			my @names;
			for (1 .. $n)
			{
				(my $name, my $attributes, $rest) = unpack('Z* a18 a*', $rest);
				push @names, $name;
			}
			$result{names} = join(',', @names);
		}
		elsif ($type eq 'D')
		{
			my ($n, $rest) = unpack('n a*', $body);
			$result{row} = [];
			for (1 .. $n)
			{
				(my $l, $rest) = unpack('N a*', $rest);
				push @{ $result{row} },
				  $l == 0xFFFFFFFF ? undef : substr($rest, 0, $l, '');
			}
		}
		elsif ($type eq 'E')
		{
			my ($code) = $body =~ /(?:^|\0)C([^\0]*)/;
			my ($message) = $body =~ /\0M([^\0]*)/;
			my ($detail) = $body =~ /\0D([^\0]*)/;
			$result{error} = $message . ($detail ? " / $detail" : '');
		}
		return \%result if $type eq 'Z';
	}
}

sub connect_as
{
	my ($user) = @_;
	require IO::Socket::UNIX;
	my $sock =
	  IO::Socket::UNIX->new(Peer => $node->host . '/.s.PGSQL.' . $node->oraport)
	  or die "could not connect: $!";
	my $body = pack('N Z* Z* Z* Z* x',
		196608, 'user', $user, 'database', 'postgres');
	$sock->syswrite(pack('N', 4 + length($body)) . $body);
	receive($sock);
	return $sock;
}

my $sock;

# Run a statement without parameters
sub sql
{
	my ($sql) = @_;
	send_message($sock, 'Q', "$sql\0");
	return receive($sock);
}

# Like this, but it must work.  Returns the first row.
sub ok_sql
{
	my ($sql) = @_;
	my $r = sql($sql);
	die "$sql: $r->{error}" if $r->{error};
	return @{ $r->{row} };
}

my %oid;

# The parameters are [ direction, type, value ]
sub parameters
{
	my (@params) = @_;
	my $using = join(', ',
		map { $_->[0] == OUT ? 'OUT' : $_->[0] == INOUT ? 'IN OUT' : 'IN' }
		  @params);
	return ($using, map { $oid{ $_->[1] } | $_->[0] } @params);
}

sub bind_execute
{
	my ($name, $formats, @params) = @_;
	send_message(
		$sock, 'B',
		pack('x Z* n n', $name, 0, scalar(@params))
		  . join('',
			map { defined($_->[2]) ? pack('N/a*', $_->[2]) : pack('N', 0xFFFFFFFF) }
			  @params)
		  . pack('n n*', scalar(@$formats), @$formats));
	send_message($sock, 'E', pack('x N', 0));
	send_message($sock, 'S', '');
	return receive($sock);
}

sub block
{
	my ($source, @params) = @_;
	my ($using, @types) = parameters(@params);

	send_message($sock, 'P',
		pack('x Z* n N*', "DO \$\$ $source \$\$ USING $using",
			scalar(@types), @types));
	return bind_execute('', [], @params);
}

# What is in a column with a reference?
sub kind
{
	my ($ref) = @_;
	return
	    !defined($ref) ? 'new'
	  : $ref eq ZERO ? 'unknown'
	  : $ref eq SAME ? 'same'
	  : length($ref) == 128 ? 'reference'
	  : "'$ref'";
}

# The error, or else the value and the kind of the reference
sub shown
{
	my ($r) = @_;
	return "error: $r->{error}" if $r->{error};
	return ($r->{row}[0] // 'null') . ' ' . kind($r->{row}[1]);
}

# Run a block that returns :c, and get its value and the kind of the reference
sub returned
{
	my ($source, @others) = @_;
	return shown(block($source, [ OUT, 'clob' ], @others));
}

sub contents
{
	my ($id) = @_;
	my ($c) = ok_sql("SELECT to_char(c) FROM lobs WHERE id = $id");
	return $c;
}

sub is_error
{
	my ($r, $want, $name) = @_;
	like($r->{error} // 'no error', $want, $name);
}

my $setup = q{
CREATE SCHEMA regress_lobs;
GRANT ALL ON SCHEMA regress_lobs TO PUBLIC;
SET search_path = regress_lobs, public;
CREATE TABLE lobs (id NUMBER, c CLOB, b BLOB, other NUMBER);
INSERT INTO lobs (id, c, b) VALUES (1, 'first', HEXTORAW('0102'));
INSERT INTO lobs (id, c) VALUES (2, 'second');
INSERT INTO lobs (id) VALUES (3);
CREATE VIEW lobs_view AS SELECT id, c FROM lobs;
CREATE TYPE lob_obj AS OBJECT (n NUMBER, c CLOB);
/
CREATE FUNCTION get_lob(i NUMBER) RETURN CLOB IS x CLOB;
BEGIN SELECT c INTO x FROM lobs WHERE id = i FOR UPDATE; RETURN x; END;
/
CREATE PROCEDURE out_lob(i NUMBER, x OUT CLOB) IS
BEGIN SELECT c INTO x FROM lobs WHERE id = i FOR UPDATE; END;
/
CREATE PROCEDURE out_unlocked(x OUT CLOB) IS
BEGIN SELECT c INTO x FROM lobs WHERE id = 1; END;
/
CREATE PROCEDURE out_new(x OUT CLOB) IS
BEGIN INSERT INTO lobs (id, c) VALUES (6, 'six') RETURNING c INTO x; END;
/
CREATE PROCEDURE append_to(x IN OUT CLOB) IS
BEGIN DBMS_LOB.WRITEAPPEND(x, 1, '+'); END;
/
CREATE PROCEDURE append_to_copy(x CLOB) IS y CLOB;
BEGIN y := x; DBMS_LOB.WRITEAPPEND(y, 1, '+'); END;
/
};
$node->safe_psql(
	'postgres',
	'CREATE USER regress_a; CREATE USER regress_b; CREATE USER regress_user;
	 CREATE USER regress_other; GRANT regress_other TO regress_user;
	 GRANT CREATE ON DATABASE postgres TO regress_a');
foreach my $type ('number', 'varchar2', 'clob', 'nclob', 'blob', 'ora_lob_ref')
{
	$oid{$type} = $node->safe_psql(
		'postgres',
		"SELECT '$type'::regtype::oid",
		connect_to_oraport => 1);
}
$node->safe_psql('postgres', $setup,
	connect_to_oraport => 1,
	extra_params => [ '--username' => 'regress_a' ]);

$sock = connect_as('regress_a');
ok_sql('SET search_path = regress_lobs, public');

#
# Without the setting, the result has the values only
#
my $r = block(
	'BEGIN SELECT c, b INTO :c, :b FROM lobs WHERE id = 1; END;',
	[ OUT, 'clob' ], [ OUT, 'blob' ]);
is($r->{names}, '$1,$2', 'no references without the setting');
ok_sql('SET ivorysql.lob_references = on');

#
# What the client gets
#
ok_sql('BEGIN');
$r = block(
	"BEGIN :n := 1; :s := 'x';
	 SELECT c, b INTO :c, :b FROM lobs WHERE id = 1 FOR UPDATE; END;",
	[ OUT, 'number' ], [ OUT, 'varchar2' ], [ OUT, 'clob' ], [ OUT, 'blob' ]);
is($r->{names}, '$1,$2,$3,$4,lob_ref_3,lob_ref_4', 'names of the columns');
is(kind($r->{row}[4]), 'reference', 'reference to the CLOB');
is(kind($r->{row}[5]), 'reference', 'reference to the BLOB');
ok_sql("SELECT * FROM ora_lob_append('$r->{row}[4]', '-c'::text, false)");
ok_sql("SELECT * FROM ora_lob_append('$r->{row}[5]', HEXTORAW('03')::bytea, false)");
is(join(' ', ok_sql('SELECT to_char(c), rawtohex(b) FROM lobs WHERE id = 1')),
	'first-c 010203', 'writes through the references');
ok_sql('ROLLBACK');

ok_sql('BEGIN');
foreach my $case (
	[
		'RETURNING INTO',
		"INSERT INTO lobs (id, c) VALUES (4, 'new') RETURNING c INTO :c;",
		'new reference'
	],
	[
		'SELECT INTO', 'SELECT c INTO :c FROM lobs WHERE id = 1;',
		'first reference'
	],
	[
		'RETURNING of UPDATE',
		"UPDATE lobs SET c = 'changed' WHERE id = 2 RETURNING c INTO :c;",
		'changed reference'
	],
	[
		'dynamic statement',
		"EXECUTE IMMEDIATE 'SELECT c FROM lobs WHERE id = 1' INTO :c;",
		'first reference'
	],
	[
		'function', ':c := get_lob(1);',
		'first reference'
	],
	[ 'procedure', 'out_lob(1, :c);', 'first reference' ],
	[
		'loop',
		'FOR r IN (SELECT c FROM lobs WHERE id = 1) LOOP :c := r.c; END LOOP;',
		'first reference'
	],
	[ 'concatenation', ':c := get_lob(1) || 2;', 'first2 new' ],
	[ 'SUBSTR', ':c := SUBSTR(get_lob(1), 2);', 'irst new' ],
	[ 'string', ":c := 'x';", 'x new' ],
	[
		'temporary LOB',
		"DBMS_LOB.CREATETEMPORARY(:c, true); DBMS_LOB.WRITEAPPEND(:c, 1, 't');",
		't new'
	],
	[ 'null', 'SELECT c INTO :c FROM lobs WHERE id = 3;', 'null new' ],
	[ 'nothing assigned', 'IF :c IS NULL THEN NULL; END IF;', 'null new' ],
	[
		'replaced by null', ':c := get_lob(1); :c := NULL;',
		'null new'
	],
	[
		'replaced', ":c := get_lob(1); :c := 'y';",
		'y new'
	],
	[ 'view', 'SELECT c INTO :c FROM lobs_view WHERE id = 1;', 'first unknown' ],
	[
		'updated before the end',
		"SELECT c INTO :c FROM lobs WHERE id = 1; UPDATE lobs SET c = 'z' WHERE id = 1;",
		'first reference'
	])
{
	my ($name, $source, $want) = @$case;
	ok_sql('SAVEPOINT s');
	is(returned("BEGIN $source END;"), $want, $name);
	ok_sql('ROLLBACK TO s');
}
is( returned(
		'DECLARE x CLOB; CURSOR cur IS SELECT c FROM lobs WHERE id = 1;
		 BEGIN OPEN cur; FETCH cur INTO x; CLOSE cur; :c := x; END;'),
	'first reference',
	'cursor and a variable');
is( returned(
		'DECLARE o lob_obj; BEGIN SELECT lob_obj(id, c) INTO o FROM lobs WHERE id = 1;
		 :c := o.c; END;'),
	'first unknown',
	'object');

# a LOB that the client sends as a value
foreach my $case (
	[ 'not used', 'IF :c IS NULL THEN NULL; END IF;', 'sent same' ],
	[
		'assigned in a branch that is not reached',
		'IF 1 = 2 THEN :c := get_lob(1); END IF;',
		'sent same'
	],
	[ 'only read', 'IF DBMS_LOB.GETLENGTH(:c) = 1 THEN :c := NULL; END IF;', 'sent same' ],
	[ 'written', "DBMS_LOB.WRITEAPPEND(:c, 1, '!');", 'sent! new' ],
	[ 'assigned', ":c := 'sent';", 'sent new' ],
	[ 'replaced', ':c := get_lob(1);', 'first reference' ])
{
	my ($name, $source, $want) = @$case;
	$r = block("BEGIN $source END;", [ INOUT, 'clob', 'sent' ]);
	is(shown($r), $want, "value of the client, $name");
}

# The block writes, and the client continues with the new reference
$r = block("BEGIN :c := get_lob(1); DBMS_LOB.WRITEAPPEND(:c, 4, '-blk'); END;",
	[ OUT, 'clob' ]);
is(shown($r), 'first-blk reference', 'block has written');
is(join(' ', ok_sql("SELECT length, is_current FROM ora_lob_append('$r->{row}[1]', '-cl'::text, false)")),
	'12 t', 'then the client');
is(contents(1), 'first-blk-cl', 'both are in the table');
ok_sql('ROLLBACK');

# Formats for each column
ok_sql('BEGIN');
send_message($sock, 'P',
	pack('Z* Z* n N*', 'st', 'DO $$ BEGIN :c := get_lob(:i); END; $$ USING OUT, IN',
		2, $oid{clob} | OUT, $oid{number}));
my @params = ([ OUT, 'clob' ], [ 0, 'number', 1 ]);
send_message($sock, 'S', '');
receive($sock);
$r = bind_execute('st', [ 0, 1 ], @params);
is("$r->{row}[0] " . length($r->{row}[1]), 'first 64', 'binary format for the reference');
is_error(bind_execute('st', [ 0, 1, 1 ], @params),
	qr/3 result formats but query has 2 columns/, 'number of formats');
ok_sql('ROLLBACK');

# The same prepared statement in other transactions and for other rows
foreach my $id (2, 1, 2)
{
	ok_sql('BEGIN');
	$params[1][2] = $id;
	$r = bind_execute('st', [], @params);
	ok_sql("SELECT * FROM ora_lob_append('$r->{row}[1]', '.'::text, false)");
	ok_sql('COMMIT');
}
is(contents(1) . contents(2), 'first.second..', 'prepared statement');
ok_sql("UPDATE lobs SET c = CASE id WHEN 1 THEN 'first' ELSE 'second' END WHERE id < 3");

#
# The client passes references
#
my $select = 'SELECT c, b FROM lobs WHERE id = 1 FOR UPDATE';

# Returns the error, or else the table, the variable, and its reference
sub passed
{
	my ($source, $mode, $query) = @_;
	ok_sql('BEGIN');
	my (undef, undef, $ref) = ok_sql($query // $select);
	my $r = block($source, [ $mode // INOUT, 'ora_lob_ref', $ref ]);
	my $result = $r->{error};
	$result //= join(' ', contents(1),
		@{ $r->{row} }
		? ($r->{row}[0] // 'null', $r->{row}[1] && $r->{row}[1] eq $ref ? 'same reference' : kind($r->{row}[1]))
		: ());
	ok_sql('ROLLBACK');
	return $result;
}

is(passed("BEGIN DBMS_LOB.WRITEAPPEND(:c, 2, 'ab'); END;"),
	'firstab firstab reference', 'IN OUT, append');
is(passed("BEGIN DBMS_LOB.WRITEAPPEND(:c, 2, 'ab'); END;", 0),
	'firstab', 'IN, append');
is(passed("BEGIN DBMS_LOB.WRITE(:c, 2, 1, 'FI'); DBMS_LOB.TRIM(:c, 4);
           DBMS_LOB.WRITEAPPEND(:c, 1, '!'); END;"),
	'FIrs! FIrs! reference', 'write, trim and append');
is(passed('BEGIN IF DBMS_LOB.GETLENGTH(:c) <> 5 THEN RAISE NO_DATA_FOUND; END IF; END;'),
	'first first same reference', 'only read');
is(passed("BEGIN :c := :c || 'x'; END;"), 'first firstx new', 'concatenation');
is(passed("BEGIN :c := :c || 'x'; DBMS_LOB.WRITEAPPEND(:c, 1, 'y'); END;"),
	'first firstxy new', 'write after an assignment');
is(passed('BEGIN :c := NULL; END;'), 'first null new', 'set to null');
is(passed('BEGIN append_to(:c); END;'), 'first+ first+ reference', 'procedure');
is(passed('BEGIN append_to_copy(:c); END;'),
	'first+ first same reference', 'copy in a procedure');
is(passed("DECLARE x CLOB := :c; BEGIN DBMS_LOB.WRITEAPPEND(x, 1, 'l'); END;"),
	'firstl first same reference', 'copy in the block');
is(passed("BEGIN EXECUTE IMMEDIATE 'BEGIN DBMS_LOB.WRITEAPPEND(:1, 1, ''d''); END;' USING IN OUT :c; END;"),
	'firstd firstd reference', 'dynamic block');
is(passed("DECLARE n NUMBER; BEGIN SELECT LENGTH(:c) INTO n FROM dual;
           DBMS_LOB.WRITEAPPEND(:c, 1, n); END;"),
	'first5 first5 reference', 'in a query');
is(passed("BEGIN UPDATE lobs SET other = 1 WHERE id = 1; DBMS_LOB.WRITEAPPEND(:c, 1, 'o'); END;"),
	'firsto firsto reference', 'another column was updated');
like(passed("BEGIN UPDATE lobs SET c = :c || '!' WHERE id = 1; DBMS_LOB.WRITEAPPEND(:c, 1, 'o'); END;"),
	qr/LOB of this reference no longer exists/, 'the LOB was replaced');
like(passed("BEGIN DBMS_LOB.WRITEAPPEND(:c, 1, 'o'); END;", INOUT, $select =~ s/FOR UPDATE//r),
	qr/row containing the LOB value is not locked/, 'the row is not locked');
is(passed("DECLARE n NUMBER; BEGIN SELECT id INTO n FROM lobs WHERE id = 1 FOR UPDATE;
           DBMS_LOB.WRITEAPPEND(:c, 1, 'o'); END;", INOUT, $select =~ s/FOR UPDATE//r),
	'firsto firsto reference', 'the block locks the row');

# The same reference twice, and after writes through it
ok_sql('BEGIN');
my (undef, undef, $ref, $blob_ref) = ok_sql($select);
$r = block("BEGIN DBMS_LOB.WRITEAPPEND(:a, 1, 'a'); DBMS_LOB.WRITEAPPEND(:b, 1, 'b');
            DBMS_LOB.WRITEAPPEND(:a, 1, 'c'); END;",
	[ INOUT, 'ora_lob_ref', $ref ], [ INOUT, 'ora_lob_ref', $ref ]);
is(contents(1), 'firstabc', 'the same reference for two parameters');
is(join(' ', $r->{row}[0], kind($r->{row}[2]), $r->{row}[1], kind($r->{row}[3])),
	'firstabc reference firstab unknown', 'the second has an older value');
ok_sql("SELECT * FROM ora_lob_append('$r->{row}[2]', 'd'::text, false)");
$r = block("BEGIN DBMS_LOB.WRITEAPPEND(:a, 1, 'e'); END;",
	[ INOUT, 'ora_lob_ref', $r->{row}[2] ]);
is(shown($r), 'firstabcde reference', 'after a write through it');
is(contents(1), 'firstabcde', 'all writes are in the table');

# BLOB
$r = block("BEGIN DBMS_LOB.WRITEAPPEND(:b, 1, HEXTORAW('ff')); END;",
	[ INOUT, 'ora_lob_ref', $blob_ref ]);
is(join(' ', ok_sql('SELECT rawtohex(b) FROM lobs WHERE id = 1')), '0102FF', 'BLOB');
ok_sql('ROLLBACK');

# Writes that are undone in the block
is(passed("BEGIN DBMS_LOB.WRITEAPPEND(:c, 1, '1'); SAVEPOINT s;
           DBMS_LOB.WRITEAPPEND(:c, 1, '2'); ROLLBACK TO s; END;"),
	'first1 first1 reference', 'ROLLBACK TO in the block');
ok_sql('BEGIN');
(undef, undef, $ref) = ok_sql($select);
ok_sql("SELECT * FROM ora_lob_append('$ref', '1'::text, false)");
ok_sql('SAVEPOINT s');
ok_sql("SELECT * FROM ora_lob_append('$ref', '2'::text, false)");
$r = block("BEGIN DBMS_LOB.WRITEAPPEND(:c, 1, '3'); ROLLBACK TO s; END;",
	[ INOUT, 'ora_lob_ref', $ref ]);
is(shown($r), 'first1 reference', 'ROLLBACK TO a savepoint of the client');
is(contents(1), 'first1', 'the same in the table');
ok_sql('ROLLBACK');

# The row of the reference is gone
ok_sql('BEGIN');
ok_sql('SAVEPOINT s');
$r = block("BEGIN INSERT INTO lobs (id, c) VALUES (5, 'five') RETURNING c INTO :c; END;",
	[ OUT, 'clob' ]);
$ref = $r->{row}[1];
ok_sql('ROLLBACK TO s');
is_error(block("BEGIN DBMS_LOB.WRITEAPPEND(:c, 1, 'x'); END;",
	[ INOUT, 'ora_lob_ref', $ref ]), qr/snapshot too old|is not locked/, 'the row was rolled back');
ok_sql('ROLLBACK');
is(returned("BEGIN SAVEPOINT s; INSERT INTO lobs (id, c) VALUES (5, 'five') RETURNING c INTO :c;
             ROLLBACK TO s; END;") =~ s/ .*//r, 'five', 'the block rolls back what it returns');

# Earlier transactions: the block can read the LOB, but not write to it
(undef, undef, $ref) = ok_sql('SELECT c, b FROM lobs WHERE id = 1');
$r = block("BEGIN :s := SUBSTR(:c, 1, 3); END;",
	[ OUT, 'varchar2' ], [ INOUT, 'ora_lob_ref', $ref ]);
is(join(' ', $r->{row}[0], $r->{row}[1], $r->{row}[2] eq $ref), 'fir first 1',
	'read a LOB of an earlier transaction');
is_error(block("BEGIN DBMS_LOB.WRITEAPPEND(:c, 1, 'x'); END;", [ 0, 'ora_lob_ref', $ref ]),
	qr/LOB locators cannot span transactions/, 'write to it');
is_error(block("BEGIN SELECT c INTO :c FROM lobs WHERE id = 1 FOR UPDATE; COMMIT;
	DBMS_LOB.WRITEAPPEND(:c, 1, 'x'); END;", [ OUT, 'clob' ]),
	qr/LOB locators cannot span transactions/, 'COMMIT in the block');
ok_sql("UPDATE lobs SET other = 2 WHERE id = 1");
is_error(block("BEGIN IF :c IS NULL THEN NULL; END IF; END;", [ 0, 'ora_lob_ref', $ref ]),
	qr/snapshot too old/, 'the row has changed');
$r = block("BEGIN SELECT c INTO :c FROM lobs WHERE id = 1 FOR UPDATE; COMMIT; END;",
	[ OUT, 'clob' ]);
is_error(sql("SELECT * FROM ora_lob_append('$r->{row}[1]', 'x'::text, false)"),
	qr/LOB locators cannot span transactions/, 'reference after a COMMIT in the block');

# Values that are not references
is_error(block('BEGIN IF :c IS NULL THEN NULL; END IF; END;', [ 0, 'ora_lob_ref', ZERO ]),
	qr/cannot use the reference of a LOB/, 'zero bytes');
is_error(block('BEGIN IF :c IS NULL THEN NULL; END IF; END;', [ 0, 'ora_lob_ref', SAME ]),
	qr/invalid LOB locator/, 'not made by the server');
is_error(block('BEGIN IF :c IS NULL THEN NULL; END IF; END;', [ 0, 'ora_lob_ref', undef ]),
	qr/the type of parameter 1 is not known/, 'null');
is_error(block('BEGIN IF :c IS NULL THEN NULL; END IF; END;', [ OUT, 'ora_lob_ref' ]),
	qr/the type of parameter 1 is not known/, 'OUT');

#
# Rights.  regress_user may run the routines of both owners, but has no rights
# on the table.
#
ok_sql('GRANT SELECT, UPDATE ON lobs TO regress_b');
$node->safe_psql(
	'postgres', q{
SET search_path = regress_lobs, public;
CREATE PROCEDURE append_b(x IN OUT CLOB) IS
BEGIN DBMS_LOB.WRITEAPPEND(x, 1, 'B'); END;
/
CREATE PROCEDURE append_auto(x IN OUT CLOB) IS PRAGMA AUTONOMOUS_TRANSACTION;
BEGIN DBMS_LOB.WRITEAPPEND(x, 1, 'A'); COMMIT; END;
/
},
	connect_to_oraport => 1,
	extra_params => [ '--username' => 'regress_b' ]);
my $owner = $sock;
$sock = connect_as('regress_user');
ok_sql('SET search_path = regress_lobs, public');
ok_sql('SET ivorysql.lob_references = on');

sub get_reference
{
	my $r = block('BEGIN out_lob(1, :c); END;', [ OUT, 'clob' ]);
	return "$r->{row}[0] " . kind($r->{row}[1]) eq 'first reference' ? $r->{row}[1] : die $r->{error};
}

sub try_append
{
	my ($ref) = @_;
	ok_sql('SAVEPOINT try');
	my $r = block('BEGIN append_b(:c); END;', [ INOUT, 'ora_lob_ref', $ref ]);
	ok_sql('ROLLBACK TO try');
	return $r->{error} // $r->{row}[0];
}

ok_sql('BEGIN');
$ref = get_reference();
is(join(' ', ok_sql("SELECT data FROM ora_lob_read_clob('$ref', 1, 100, false)")),
	'first', 'read what the result had, too');
ok_sql('SAVEPOINT s');
is_error(sql("SELECT * FROM ora_lob_append('$ref', 'x'::text, false)"),
	qr/permission denied for table lobs/, 'write without rights');
ok_sql('ROLLBACK TO s');
$r = block('BEGIN IF :c IS NULL THEN NULL; END IF; END;', [ INOUT, 'ora_lob_ref', $ref ]);
is($r->{row}[0], 'first', 'the block can read the LOB');
like(try_append($ref), qr/permission denied for table lobs/,
	'a routine of another owner writes');
foreach my $case (
	[ 'copy', 'x := :c; append_b(x);' ],
	[ 'nested routine', 'append_nested(:c);' ],
	[ 'dynamic block', "EXECUTE IMMEDIATE 'BEGIN append_b(:1); END;' USING IN OUT :c;" ],
	[ 'dynamic CALL', "EXECUTE IMMEDIATE 'CALL append_b(:1)' USING IN OUT :c;" ],
	[ 'collection', 'l(1) := :c; x := l(1); append_b(x);' ],
	[
		'handled exception',
		'BEGIN append_b(:c); EXCEPTION WHEN OTHERS THEN NULL; END; append_b(:c);'
	],
	[ 'after ROLLBACK TO', 'SAVEPOINT x; x := :c; ROLLBACK TO x; append_b(x);' ])
{
	my ($name, $source) = @$case;
	ok_sql('SAVEPOINT try');
	is_error(
		block(
			"DECLARE x CLOB; TYPE t IS TABLE OF CLOB INDEX BY PLS_INTEGER; l t;
			 PROCEDURE append_nested(y IN OUT CLOB) IS BEGIN append_b(y); END;
			 BEGIN $source END;",
			[ INOUT, 'ora_lob_ref', $ref ]),
		qr/permission denied for table lobs/,
		"the same, $name");
	ok_sql('ROLLBACK TO try');
}
# In another transaction, there is another error for those with the rights
sub append_elsewhere
{
	my ($want, $rights) = @_;
	foreach my $case (
		[ 'autonomous transaction', 'append_auto(:c);' ],
		[ 'after COMMIT', 'COMMIT; append_b(:c);' ])
	{
		my ($name, $source) = @$case;
		ok_sql('BEGIN');
		my $ref = get_reference();
		is_error(block("BEGIN $source END;", [ INOUT, 'ora_lob_ref', $ref ]),
			$want, "$name, $rights");
		ok_sql('ROLLBACK');
	}
}
append_elsewhere(qr/permission denied for table lobs/, 'without rights');

# the state of the row makes no difference without rights
ok_sql('BEGIN');
$r = block('BEGIN out_unlocked(:c); END;', [ OUT, 'clob' ]);
like(try_append($r->{row}[1]), qr/permission denied for table lobs/, 'the same, row not locked');
ok_sql('SAVEPOINT s');
$r = block('BEGIN out_new(:c); END;', [ OUT, 'clob' ]);
ok_sql('ROLLBACK TO s');
like(try_append($r->{row}[1]), qr/permission denied for table lobs/, 'the same, row was rolled back');
ok_sql('ROLLBACK');

# earlier transactions need the right to read, whether the row has changed or not
sub use_old
{
	my $r = block('BEGIN IF :c IS NULL THEN NULL; END IF; END;', [ INOUT, 'ora_lob_ref', $ref ]);
	return $r->{error} // $r->{row}[0];
}
ok_sql('BEGIN');
$ref = get_reference();
ok_sql('COMMIT');
like(use_old(), qr/permission denied for table lobs/, 'earlier transaction without rights');
$node->safe_psql('postgres', 'GRANT SELECT ON regress_lobs.lobs TO regress_user');
is(use_old(), 'first', 'earlier transaction with the right to read');
$node->safe_psql('postgres',
	'ALTER TABLE regress_lobs.lobs ENABLE ROW LEVEL SECURITY;
	 CREATE POLICY r ON regress_lobs.lobs FOR SELECT TO regress_user USING (id = 2)');
my $invisible = use_old();
like($invisible, qr/snapshot too old/, 'the row is hidden by a policy');
$node->safe_psql('postgres', 'DROP POLICY r ON regress_lobs.lobs;
	ALTER TABLE regress_lobs.lobs DISABLE ROW LEVEL SECURITY;
	UPDATE regress_lobs.lobs SET other = 3 WHERE id = 1');
is(use_old(), $invisible, 'the same error if the row has changed');
$node->safe_psql('postgres', 'REVOKE ALL ON regress_lobs.lobs FROM regress_user');
like(use_old(), qr/permission denied for table lobs/, 'without rights if the row has changed');

# rights to read only, and for both
foreach my $case (
	[ 'SELECT (c)', qr/permission denied for table lobs/ ],
	[ 'SELECT (c), UPDATE (other)', qr/permission denied for table lobs/ ],
	[ 'SELECT (c), UPDATE (c)', qr/^firstB$/ ])
{
	my ($rights, $want) = @$case;
	$node->safe_psql('postgres',
		"REVOKE ALL ON regress_lobs.lobs FROM regress_user;
		 GRANT $rights ON regress_lobs.lobs TO regress_user");
	ok_sql('BEGIN');
	like(try_append(get_reference()), $want, "with $rights");
	ok_sql('ROLLBACK');
}

append_elsewhere(qr/LOB locators cannot span transactions/, 'with rights');

# Get a reference and write, in a block and with the function for clients.  Both
# must give the same error.
sub get_hidden_error
{
	my ($source, $undo) = @_;
	ok_sql('BEGIN');
	ok_sql('SAVEPOINT s');
	my $ref = block($source, [ OUT, 'clob' ])->{row}[1];
	ok_sql('ROLLBACK TO s') if $undo;
	my $error = try_append($ref);
	my $r = sql("SELECT * FROM ora_lob_append('$ref', 'x'::text, false)");
	is($r->{error}, $error, 'the same error from ora_lob_append');
	ok_sql('ROLLBACK');
	return $error;
}

# row-level security, which doesn't concern the two owners
$node->safe_psql('postgres',
	'GRANT SELECT, UPDATE ON regress_lobs.lobs TO regress_user;
	 ALTER TABLE regress_lobs.lobs ENABLE ROW LEVEL SECURITY;
	 CREATE POLICY b ON regress_lobs.lobs TO regress_b USING (true);
	 CREATE POLICY r ON regress_lobs.lobs FOR SELECT TO regress_user USING (true);
	 CREATE POLICY w ON regress_lobs.lobs FOR UPDATE TO regress_user USING (id = 2)');
my $hidden = get_hidden_error('BEGIN out_lob(1, :c); END;');
like($hidden, qr/cannot use the LOB of this row/, 'a policy forbids to update the row');
$node->safe_psql('postgres',
	'ALTER POLICY w ON regress_lobs.lobs USING (true);
	 ALTER POLICY r ON regress_lobs.lobs USING (id = 2)');
is(get_hidden_error('BEGIN out_lob(1, :c); END;'), $hidden, 'a policy hides the row');
$node->safe_psql('postgres', 'ALTER POLICY r ON regress_lobs.lobs USING (true)');
is(get_hidden_error('BEGIN out_unlocked(:c); END;'), $hidden, 'the row is not locked');
is(get_hidden_error('BEGIN out_new(:c); END;', 1), $hidden, 'the row was rolled back');
$node->safe_psql('postgres',
	'ALTER POLICY w ON regress_lobs.lobs USING (id = 1)');
ok_sql('BEGIN');
is(try_append(get_reference()), 'firstB', 'a policy allows it');

# another role
$ref = get_reference();
ok_sql('SET ROLE regress_other');
like(try_append($ref), qr/permission denied for LOB reference/, 'SET ROLE after getting the reference');
ok_sql('RESET ROLE');
is(try_append($ref), 'firstB', 'and back');
ok_sql('ROLLBACK');

$sock = $owner;
is(contents(1), 'first', 'the table has not changed');

$node->stop;
done_testing();
