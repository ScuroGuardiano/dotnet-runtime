#!/usr/bin/perl
# Prints "<test path pattern>\t<issue>" for the ExcludeList items of src/tests/issues.targets
# that apply to linux-x64 CoreCLR (JIT mode). MSBuild itself drops the items, whose wildcards
# match no files outside the test tree's own layout.
use strict;
use warnings;

my %props = (XunitTestBinBase => 'BIN', RuntimeFlavor => 'coreclr', TargetArchitecture => 'x64',
             TargetOS => 'linux', TargetsWindows => 'false');
local $/;
my $xml = <>;
while ($xml =~ m{<ItemGroup(?:\s+Condition\s*=\s*"([^"]*)")?\s*>(.*?)</ItemGroup>}gs) {
    my ($cond, $body) = ($1, $2);
    next if defined($cond) && !evaluate($cond);
    while ($body =~ m{<ExcludeList\s+Include\s*=\s*"([^"]*)"\s*(?:/>|>(.*?)</ExcludeList>)}gs) {
        my ($path, $meta) = ($1, $2 // '');
        my ($issue) = $meta =~ m{<Issue>(.*?)</Issue>}s;
        $issue //= '';
        $issue =~ s/\s+/ /g;
        $path =~ s/\$\(XunitTestBinBase\)//;
        $path =~ s{^/+}{};
        $path =~ s{/\*\*?$}{};
        print "$path\t$issue\n";
    }
}

sub evaluate {
    my ($c) = @_;
    $c =~ s/\$\((\w+)\)/$props{$1} \/\/ ''/ge;
    $c =~ s/&amp;/&/g;
    # 'a' == 'b' -> string comparisons, and/or -> perl
    $c =~ s/'([^']*)'\s*==\s*'([^']*)'/(lc($1) eq lc($2)) ? ' 1 ' : ' 0 '/ge;
    $c =~ s/'([^']*)'\s*!=\s*'([^']*)'/(lc($1) ne lc($2)) ? ' 1 ' : ' 0 '/ge;
    $c =~ s/\band\b/&&/gi;
    $c =~ s/\bor\b/||/gi;
    die "cannot evaluate condition: $c\n" if $c =~ /[^0-9\s&|()!]/;
    return eval $c;
}
