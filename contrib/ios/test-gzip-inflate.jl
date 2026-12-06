# This file is a part of Julia. License is MIT: https://julialang.org/license

# Check Pkg's spawn-free archive path against the subprocess path it replaces.
#
# stdlib/patches/Pkg-spawn-free-gzip.patch teaches Pkg.PlatformEngines to
# decompress gzip (zlib via Zlib_jll) and zstd (libzstd via Zstd_jll) in this
# process instead of piping a tarball through a bundled executable, because
# iOS forbids fork/exec for third-party apps.  On iOS that path is the only
# one there is; everywhere else `JULIA_PKG_NO_SUBPROCESS=1` selects it, which
# is what this script uses to compare the two implementations on a machine
# that can run both.
#
# Run it with the build's own julia, e.g.
#
#     usr/bin/julia contrib/ios/test-gzip-inflate.jl
#
# It exercises the *installed* Pkg (`Base.IOS` and the patch state included),
# so a failure here is a failure of what the iOS sysimage would bake.

using Test, Pkg, Tar, SHA

const PE = Pkg.PlatformEngines

(isdefined(PE, :GzipInflateStream) && isdefined(PE, :ZstdDecompressStream)) || error("""
    Pkg.PlatformEngines is missing GzipInflateStream or ZstdDecompressStream, so
    stdlib/patches/Pkg-spawn-free-gzip.patch was not applied to this build's
    Pkg checkout.  Run `make distclean-Pkg && make` (patches are applied at
    extraction time; see deps/tools/stdlib-external.mk).""")

println("Base.IOS              = ", Base.IOS)
println("PE.can_spawn()        = ", PE.can_spawn())
println("Zlib_jll.libz_path    = ", PE.Zlib_jll.libz_path)
println("Zstd_jll.libzstd_path = ", PE.Zstd_jll.libzstd_path)
println("sizeof(PE.ZStream)    = ", sizeof(PE.ZStream))
println()

nospawn(f) = withenv(f, "JULIA_PKG_NO_SUBPROCESS" => "1")

function make_tree(root; nfiles::Int, filesize::Int)
    mkpath(root)
    for i in 1:nfiles
        d = joinpath(root, "d$(i % 5)")
        mkpath(d)
        write(joinpath(d, "f$i.bin"), rand(UInt8, filesize))
    end
    mkpath(joinpath(root, "empty_dir"))
    write(joinpath(root, "text.txt"), repeat("the quick brown fox\n", 500))
    return root
end

relfiles(root) = sort!(String[relpath(joinpath(d, f), root)
                             for (d, _, fs) in walkdir(root) for f in fs])

function same_tree(a, b)
    fa, fb = relfiles(a), relfiles(b)
    fa == fb || return false
    all(read(joinpath(a, f)) == read(joinpath(b, f)) for f in fa)
end

# Raw decompressed bytes, via each of the two implementations.
inproc_bytes(tarball) = nospawn() do
    PE.open_tarball(read, tarball)
end
subproc_bytes(tarball) = open(read, PE.get_extract_cmd(tarball))

@testset "Pkg spawn-free decompression (gzip + zstd)" begin
    tmp = mktempdir()

    @testset "predicate" begin
        @test PE.can_spawn() == !Base.IOS
        nospawn() do
            @test PE.can_spawn() == false
        end
    end

    # `package` compresses via external tools — giving us reference archives
    # for both gzip and zstd.
    small = make_tree(joinpath(tmp, "small"); nfiles = 4, filesize = 200)
    big   = make_tree(joinpath(tmp, "big");   nfiles = 40, filesize = 200_000)
    small_gz  = joinpath(tmp, "small.tar.gz")
    big_gz    = joinpath(tmp, "big.tar.gz")
    small_zst = joinpath(tmp, "small.tar.zst")
    big_zst   = joinpath(tmp, "big.tar.zst")

    PE.can_spawn() || error("""
        This script compares the two implementations, so it has to run
        somewhere both work — a machine that can spawn `7z`/`zstd`.  On a
        device there is nothing to compare against.""")
    PE.package(small, small_gz)
    PE.package(big, big_gz)
    PE.package(small, small_zst)
    PE.package(big, big_zst)

    @test PE.detect_archive_format(small_gz)  == "gzip"
    @test PE.detect_archive_format(small_zst) == "zstd"

    # The reference tree hashes, taken through the path being replaced.
    small_hash = Base.SHA1(open(Tar.tree_hash, PE.get_extract_cmd(small_gz)))
    big_hash   = Base.SHA1(open(Tar.tree_hash, PE.get_extract_cmd(big_gz)))

    for (fmt, small_arc, big_arc) in (("gzip", small_gz, big_gz),
                                      ("zstd", small_zst, big_zst))
        @testset "$fmt: decompressed bytes are identical" begin
            @test inproc_bytes(small_arc) == subproc_bytes(small_arc)
            @test inproc_bytes(big_arc) == subproc_bytes(big_arc)
            # The big fixture must actually cross the stream's buffer
            # boundaries, or the multi-fill path never runs.
            @test length(inproc_bytes(big_arc)) > 8 * PE.Z_BUFSIZE
        end

        @testset "$fmt: unpack" begin
            for (name, arc, src) in (("small", small_arc, small), ("big", big_arc, big))
                with_sub = joinpath(tmp, "sub-$fmt-$name")
                without  = joinpath(tmp, "nospawn-$fmt-$name")
                PE.unpack(arc, with_sub)
                nospawn() do
                    PE.unpack(arc, without)
                end
                @test same_tree(with_sub, without)
                @test same_tree(with_sub, src)
                @test !isempty(relfiles(without))
            end
        end

        @testset "$fmt: verify_archive_tree_hash" begin
            wrong = Base.SHA1("0" ^ 40)
            for (arc, hash) in ((small_arc, small_hash), (big_arc, big_hash))
                @test PE.verify_archive_tree_hash(arc, hash)
                @test PE.verify_archive_tree_hash(arc, wrong) == false
                nospawn() do
                    @test PE.verify_archive_tree_hash(arc, hash)
                    # A wrong hash must be rejected on its merits, not because
                    # decompression fell over.
                    @test PE.verify_archive_tree_hash(arc, wrong) == false
                end
            end
        end

        @testset "$fmt: corrupt archive is reported, not crashed on" begin
            bad = joinpath(tmp, "bad-$fmt.tar")
            bytes = read(big_arc)
            bytes[5000:5200] .= 0xff
            write(bad, bytes)
            nospawn() do
                # Catches the failure and warns, matching the subprocess path.
                @test PE.verify_archive_tree_hash(bad, big_hash) == false
                # unpack lets it through, as a domain error rather than a spawn one.
                @test_throws Exception PE.unpack(bad, joinpath(tmp, "bad-out-$fmt"))
            end
        end

        @testset "$fmt: truncated archive is an EOFError" begin
            cut = joinpath(tmp, "cut-$fmt.tar")
            write(cut, read(big_arc)[1:5000])
            nospawn() do
                @test_throws EOFError PE.open_tarball(read, cut)
            end
        end
    end

    @testset "concatenated frames/members" begin
        for (fmt, small_arc) in (("gzip", small_gz), ("zstd", small_zst))
            raw = read(small_arc)
            expected = inproc_bytes(small_arc)
            concat = joinpath(tmp, "concat-$fmt")
            write(concat, vcat(raw, raw))
            @test inproc_bytes(concat) == vcat(expected, expected)
        end
    end

    @testset "incremental reads, bytesavailable, eof, and idempotent close" begin
        for (fmt, arc) in (("gzip", small_gz), ("zstd", small_zst))
            expected = inproc_bytes(arc)
            got = UInt8[]
            nospawn() do
                PE.open_tarball(arc) do io
                    @test !eof(io)
                    # Exercise byte-by-byte read(::IO, UInt8), odd chunk readbytes!,
                    # and bytesavailable across the internal buffer.
                    push!(got, read(io, UInt8))
                    @test bytesavailable(io) >= 0
                    chunk = Vector{UInt8}(undef, 13)
                    while !eof(io)
                        nr = readbytes!(io, chunk, length(chunk))
                        nr == 0 && break
                        append!(got, @view chunk[1:nr])
                    end
                    @test eof(io)
                    close(io)
                    close(io) # second close must be a safe no-op
                end
            end
            @test got == expected
        end
    end

    @testset "empty-directory tarball round-trip" begin
        empty_src = mkpath(joinpath(tmp, "empty-src"))
        for (fmt, ext) in (("gzip", "tar.gz"), ("zstd", "tar.zst"))
            arc = joinpath(tmp, "empty.$ext")
            PE.package(empty_src, arc)
            out = joinpath(tmp, "empty-out-$fmt")
            nospawn() do
                PE.unpack(arc, out)
            end
            @test isdir(out)
            @test isempty(relfiles(out))
        end
    end

    @testset "formats with no in-process decoder are refused by name" begin
        for (fmt, ext, magic) in (
            ("xz",    "tar.xz",  UInt8[0xFD, 0x37, 0x7A, 0x58, 0x5A, 0x00, 0x00]),
            ("bzip2", "tar.bz2", UInt8[0x42, 0x5A, 0x68, 0x39, 0x31, 0x41, 0x59]),
            ("lz4",   "tar.lz4", UInt8[0x04, 0x22, 0x4D, 0x18, 0x64, 0x40, 0xa7]),
        )
            f = joinpath(tmp, "fake.$ext")
            write(f, magic)
            @test PE.detect_archive_format(f) == fmt
            nospawn() do
                @test_throws "$fmt archive" PE.open_tarball(read, f)
            end
        end
    end

    @testset "package refuses to compress without a subprocess" begin
        err = nospawn() do
            try
                PE.package(small, joinpath(tmp, "nope.tar.gz"))
                nothing
            catch e
                e
            end
        end
        @test err isa ErrorException
        @test occursin("cannot create compressed archives", err.msg)
        # Specifically NOT a spawn failure.
        @test !occursin("could not spawn", err.msg)
    end
end
