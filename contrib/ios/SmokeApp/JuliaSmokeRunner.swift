import Foundation
import Julia
import JuliaInit

public struct SmokeCheckResult: Identifiable, Sendable {
    public let id = UUID()
    public let name: String
    public let passed: Bool
    public let detail: String
}

public struct SmokeReport: Sendable {
    public let checks: [SmokeCheckResult]
    public let log: String
    public var allPassed: Bool { !checks.isEmpty && checks.allSatisfy(\.passed) }
}

/// Runs the Julia iOS smoke test suite on a single dedicated worker thread,
/// honoring Julia's main-thread ownership rule (see `julia_ios_init.h`).
/// Because `jl_init` cannot be re-entered after `jl_atexit_hook`, repeated
/// calls return the cached result from the first run.
public enum JuliaSmokeRunner {
    private static let lock = NSLock()
    private static var cachedReport: SmokeReport?

    public static func runAll() async -> SmokeReport {
        lock.lock()
        if let existing = cachedReport {
            lock.unlock()
            return existing
        }
        lock.unlock()

        let report: SmokeReport = await withCheckedContinuation { continuation in
            let thread = Thread {
                let result = runSynchronouslyOnCurrentThread()
                continuation.resume(returning: result)
            }
            thread.name = "org.julialang.smoke"
            // Give the interpreter and BLAS generous stack headroom on iOS
            // (secondary pthreads default to 512 KiB on iOS).
            thread.stackSize = 8 * 1024 * 1024
            thread.start()
        }

        lock.lock()
        cachedReport = report
        lock.unlock()
        return report
    }

    private static func evalBool(_ code: String) -> (Bool, String) {
        guard let val = jl_eval_string(code) else {
            return (false, exceptionString())
        }
        if jl_exception_occurred() != nil {
            return (false, exceptionString())
        }
        return (jl_unbox_bool(val) != 0, "ok")
    }

    private static func evalString(_ code: String) -> (String?, String?) {
        guard let val = jl_eval_string(code) else {
            return (nil, exceptionString())
        }
        if jl_exception_occurred() != nil {
            return (nil, exceptionString())
        }
        guard let ptr = jl_string_ptr(val) else {
            return (nil, "result was not a String")
        }
        return (String(cString: ptr), nil)
    }

    private static func exceptionString() -> String {
        guard let exc = jl_exception_occurred() else {
            return "unknown Julia error"
        }
        jl_exception_clear()
        return String(cString: jl_typeof_str(exc))
    }

    private static func runSynchronouslyOnCurrentThread() -> SmokeReport {
        var checks: [SmokeCheckResult] = []
        var lines: [String] = []

        func record(_ name: String, _ passed: Bool, _ detail: String) {
            checks.append(SmokeCheckResult(name: name, passed: passed, detail: detail))
            lines.append("[\(passed ? "PASS" : "FAIL")] \(name): \(detail)")
        }

        guard let fwUrl = Bundle.main.privateFrameworksURL?
            .appendingPathComponent("Julia.framework"),
              let resUrl = Bundle.main.url(
                forResource: "julia-runtime-resources",
                withExtension: nil
              )
        else {
            record("Bundle layout", false, "Julia.framework or julia-runtime-resources missing")
            return SmokeReport(checks: checks, log: lines.joined(separator: "\n"))
        }

        let appSupport = FileManager.default.urls(
            for: .applicationSupportDirectory,
            in: .userDomainMask
        )[0]
        try? FileManager.default.createDirectory(
            at: appSupport,
            withIntermediateDirectories: true
        )
        let depotUrl = appSupport.appendingPathComponent("julia-depot")

        // Check whether the app bundle resources directory is read-only
        // (expected on physical iOS devices; writable on Simulator).
        let probePath = resUrl.appendingPathComponent(".smoke-write-probe")
        let bundleWritable = FileManager.default.createFile(atPath: probePath.path, contents: nil)
        if bundleWritable {
            try? FileManager.default.removeItem(at: probePath)
        }
        #if targetEnvironment(simulator)
        record("Bundle write posture", true, "simulator (writable=\(bundleWritable))")
        #else
        record("Bundle read-only (device)", !bundleWritable,
               bundleWritable ? "unexpectedly writable" : "read-only as expected")
        #endif

        // Initialize with default settings (no explicit fallback override).
        let initRc = julia_ios_init_with_paths(fwUrl.path, resUrl.path, depotUrl.path)
        record("julia_ios_init_with_paths", initRc == 0, "rc=\(initRc)")
        if initRc != 0 {
            return SmokeReport(checks: checks, log: lines.joined(separator: "\n"))
        }

        let blasRc = julia_ios_blas_report()
        record("julia_ios_blas_report", blasRc == 0, "rc=\(blasRc)")

        let ccallFailures = julia_ios_ccall_selftest()
        record("julia_ios_ccall_selftest (libffi)", ccallFailures == 0,
               ccallFailures == 0 ? "all cases passed" : "\(ccallFailures) failure(s)")

        #if !targetEnvironment(simulator)
        let (cfuncRejected, cfuncErr) = evalBool("""
            let m = Module()
                fn = Core.eval(m, :(f() = @cfunction(identity, Any, (Any,))))
                try
                    Base.invokelatest(fn)
                    false
                catch e
                    occursin("cfunction", sprint(showerror, e))
                end
            end
        """)
        record("@cfunction rejected without crash", cfuncRejected, cfuncErr)
        #endif

        let (envOk, envDetail) = evalBool("""
            Base.IOS === true &&
            Base.USE_GPL_LIBS === false &&
            Base.JLOptions().compile_enabled == 3 &&
            get(ENV, "JULIA_PKG_OFFLINE", "") == "true" &&
            get(ENV, "JULIA_PKG_PRECOMPILE_AUTO", "") == "0"
        """)
        record("Runtime flags & env defaults", envOk, envDetail)

        let (infoStr, infoErr) = evalString("""
            "Julia $(VERSION), CPU=$(Sys.CPU_NAME), heap_hint=$(div(Base.JLOptions().heap_size_hint, 1024*1024)) MiB"
        """)
        if let infoStr {
            lines.append("INFO: \(infoStr)")
            #if targetEnvironment(simulator)
            record("Jetsam heap_size_hint", true, infoStr)
            #else
            let (hintOk, _) = evalBool("Base.JLOptions().heap_size_hint > 0")
            record("Jetsam heap_size_hint (device)", hintOk, infoStr)
            #endif
        } else {
            record("System info & Jetsam hint", false, infoErr ?? "error")
        }

        _ = jl_eval_string("using SuiteSparse_jll, Zlib_jll, Zstd_jll, LibGit2_jll, LinearAlgebra, Libdl")
        if jl_exception_occurred() != nil {
            record("Load stdlib JLLs", false, exceptionString())
        } else {
            let (ssOk, ssDetail) = evalBool("""
                !isempty(SuiteSparse_jll.libamd_path) &&
                !isempty(SuiteSparse_jll.libklu_path) &&
                Libdl.dlopen("libcholmod"; throw_error=false) === nothing &&
                Libdl.dlopen("libumfpack"; throw_error=false) === nothing
            """)
            record("SuiteSparse_jll (no GPL)", ssOk, ssDetail)

            let (libOk, libDetail) = evalBool("""
                !isempty(unsafe_string(ccall((:zlibVersion, Zlib_jll.libz), Cstring, ()))) &&
                ccall((:ZSTD_versionNumber, Zstd_jll.libzstd), Cuint, ()) > 0 &&
                (ccall((:git_libgit2_features, LibGit2_jll.libgit2), Cint, ()) & Cint(2)) != 0
            """)
            record("Zlib + Zstd + LibGit2 HTTPS", libOk, libDetail)

            let (laStr, laErr) = evalString("""
                let
                    n = 128
                    A = Matrix{Float64}(undef, n, n)
                    for j in 1:n, i in 1:n
                        A[i, j] = Float64((i * 7 + j * 13) % 97) / 97.0
                    end
                    for i in 1:n; A[i, i] += 10.0; end
                    t0 = time_ns()
                    C = A * A
                    F = LinearAlgebra.lu(A)
                    dt_ms = round((time_ns() - t0) / 1e6; digits=2)
                    dot11 = 0.0
                    for k in 1:n; dot11 += A[1, k] * A[k, 1]; end
                    ok = isapprox(F.L * F.U, A[F.p, :]) && isapprox(C[1, 1], dot11)
                    ok || error("LinearAlgebra numerical mismatch")
                    "128x128 GEMM + LU ok in $(dt_ms) ms (LAPACK $(LinearAlgebra.LAPACK.version()))"
                end
            """)
            record("LinearAlgebra BLAS + LAPACK", laStr != nil, laStr ?? (laErr ?? "failed"))
        }

        let (depotOk, depotDetail) = evalBool("""
            let
                d = joinpath(first(DEPOT_PATH), "smoke-probe")
                mkpath(d)
                p = joinpath(d, "ok.txt")
                write(p, "ios")
                ok = read(p, String) == "ios"
                rm(d; recursive=true, force=true)
                ok
            end
        """)
        record("Writable primary depot", depotOk, depotDetail)

        julia_ios_atexit()
        return SmokeReport(checks: checks, log: lines.joined(separator: "\n"))
    }
}
