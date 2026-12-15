# This file is a part of Julia. License is MIT: https://julialang.org/license

# The names of the tests `runtests.jl all` would run that fall in one shard,
# separated by spaces, for .github/workflows/linux.yml.  A test's shard is a
# function of its name alone, so two test trees with the same test names
# split them alike.
#
# Usage: julia linux-test-shard.jl <test directory> <shards> <shard, 1-based>

include(joinpath(abspath(ARGS[1]), "choosetests.jl"))
const nshards, shard = parse(Int, ARGS[2]), parse(Int, ARGS[3])
print(join(filter(t -> sum(Int, codeunits(t)) % nshards == shard - 1,
                  choosetests(["all"]).tests), " "))
