# Copyright (c) 2026-2027, IvorySQL Global Development Team

#
# compare_integer_types.pl
#    Compare the results of the regression tests, run with the default value of
#    ivorysql.integer_types, with the differences that are expected.
#
# The expected files are made with the value "postgres", so that they stay close
# to those of PostgreSQL.  With "oracle", INTEGER is NUMBER(38,0), and a + 1 is a
# NUMBER: there is no overflow of an integer, and the plans contain conversions.
# The differences that remain without such conversions, without the names of these
# types, without alignment and without query plans, whose costs are others, are in
# the file integer_types.diff.
#
# Usage: compare_integer_types.pl SRCDIR OUTPUTDIR [--update]
#
# With --update, integer_types.diff is written again.  Read its changes before you
# commit them.
#
# src/oracle_test/regress/compare_integer_types.pl
#

use strict;
use warnings FATAL => 'all';

use File::Temp;

my ($srcdir, $outputdir, $update) = @ARGV;
die "usage: $0 SRCDIR OUTPUTDIR [--update]\n" if !defined $outputdir;
my $diff_file = "$srcdir/integer_types.diff";
my $tempdir = File::Temp->newdir();

# Write a copy of a file without the alignment of columns and without what is
# expected to differ everywhere.  Returns the name of the copy.
sub normalize
{
	my ($file, $copy) = @_;

	open my $in, '<:raw', $file or die "could not open \"$file\": $!\n";
	open my $out, '>:raw', "$tempdir/$copy" or die "could not open \"$copy\": $!\n";
	my $plan = 0;
	while (my $line = <$in>)
	{
		# leave out a query plan
		$plan = 1 if $line =~ /^\s*QUERY PLAN\s*$/;
		if ($plan)
		{
			$plan = 0 if $line =~ /^\(\d+ rows?\)/;
			next;
		}

		# 'n'::number, (a)::number and the conversion back to an integer
		my $type = qr/(?:number\b(?:\(38,0\))?|(?:integer|smallint|pg_catalog\.int[248])\b)/;
		$line =~ s/'(-?[0-9.]+)'::$type/$1/g;
		$line =~ s/::$type//g;

		# the type of a column or an argument that is an INTEGER
		$line =~ s/\bnumber\(38,0\)|\b(?:integer|smallint|pg_catalog\.int[24])\b/integer/g;
		$line =~ s/(\binteger\s*\|.*\|\s*)main\b/$1plain/;

		# OIDs that initdb or the tests have assigned
		$line =~ s/\bpg_toast_\d+/pg_toast_N/g;
		$line =~ s/\b1[2-6]\d{3}\b/OID/g;
		$line =~ s/\bAAA[A-Za-z]{3}AAA[A-Za-z0-9+\/]{9}\b/ROWID/g;
		$line =~ s/OPERATOR\(pg_catalog\.([-+*])\)/$1/g;
		$line =~ s/'(-?[0-9]+)'/$1/g;
		$line =~ s/[()]//g;

		# a line that psql continues, the width of columns and the centering
		$line =~ s/\s*\+?\s*$//;
		$line =~ s/-{2,}/--/g;
		$line =~ s/--(\+--)+/--/g;
		$line =~ s/\s*\|\s*/|/g;
		$line =~ s/\s+/ /g;
		$line =~ s/^ //;
		print $out "$line\n";
	}
	close $in;
	close $out;
	return "$tempdir/$copy";
}

# The differences of two files, without line numbers
sub compare
{
	my ($expected, $result) = @_;

	my $diff = `diff -U0 "$expected" "$result"`;
	die "diff failed\n" if ($? >> 8) > 1;
	my @lines = split /\n/, $diff;
	splice(@lines, 0, 2);
	return join('', map { /^@@/ ? "@@\n" : "$_\n" } @lines);
}

my $differences = '';
my $failed = 0;

open my $schedule, '<', "$srcdir/parallel_schedule"
  or die "could not open the schedule: $!\n";
while (my $line = <$schedule>)
{
	next if $line !~ /^test:\s*(.*)$/;
	foreach my $test (split ' ', $1)
	{
		my $result = "$outputdir/results/$test.out";
		if (!-e $result)
		{
			print "$test has no result\n";
			$failed = 1;
			next;
		}
		$result = normalize($result, 'result');

		# Some tests have more than one expected file.  The best one counts.
		my $best;
		foreach my $suffix ('', map { "_$_" } 0 .. 9)
		{
			my $expected = "$srcdir/expected/$test$suffix.out";
			next if !-e $expected;
			my $diff = compare(normalize($expected, 'expected'), $result);
			$best = $diff if !defined $best || length($diff) < length($best);
		}
		die "$test has no expected file\n" if !defined $best;
		$differences .= "=== $test\n$best" if $best ne '';
	}
}
close $schedule;
exit 1 if $failed;

my $new_file = $update ? $diff_file : "$outputdir/integer_types.diff.new";
open my $out, '>:raw', $new_file or die "could not open \"$new_file\": $!\n";
print $out $differences;
close $out;
exit 0 if $update;

if (system('diff', '-U3', $diff_file, $new_file) != 0)
{
	print "\nThe tests have other differences than those in $diff_file.\n"
	  . "If they are correct, run \"make oracle-update-integer-types\".\n";
	exit 1;
}
unlink $new_file;
print "All differences are expected.\n";
