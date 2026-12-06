# Julia iOS Device Smoke App

Minimal SwiftUI + XCTest harness for validating a built Julia iOS XCFramework
set on a **physical iPhone/iPad** (or in the iOS Simulator).

The CI simulator runs under macOS kernel rules, so real device constraints —
W^X / AMFI signature checks, read-only app bundle, `os_proc_available_memory()`
Jetsam heap hints, A-series CPU detection (`Sys.CPU_NAME`), and Accelerate AMX
performance — can only be exercised on physical hardware.

## Setup in Xcode

1. Build the XCFramework set and generated SwiftPM package:

   ```bash
   contrib/ios/build-xcframework.sh build-ios
   ```

   This produces `build-ios/Package.swift`, `build-ios/xcframeworks/`,
   `build-ios/Sources/JuliaInit/`, and `build-ios/julia-runtime-resources/`.

2. In Xcode, create a new **iOS App** project (SwiftUI, Minimum Deployments:
   **iOS 16.4**, include a Unit Testing Bundle if you want XCTest).

3. Add the generated local Swift Package:
   - **File -> Add Package Dependencies... -> Add Local...** -> select `build-ios/`.
   - Link the **`Julia`** library product to your App target.  SwiftPM
     automatically embeds and signs every `.xcframework` in `xcframeworks/`
     and exposes `JuliaInit` (`julia_ios_init.h`) and `Julia` (`julia.h`).

4. Add runtime resources to the App target:
   - Drag `build-ios/julia-runtime-resources` into the project navigator with
     **"Create folder references"** (blue folder icon) checked and your App
     target selected.  Verify it appears under **Build Phases -> Copy Bundle
     Resources**.

5. Add the Swift files from this directory (`contrib/ios/SmokeApp/`):
   - Add `JuliaSmokeApp.swift`, `ContentView.swift`, and `JuliaSmokeRunner.swift`
     to your App target (replacing Xcode's template `ContentView.swift` / App
     file).
   - Optionally add `JuliaSmokeTests.swift` to your Unit Test target.

6. Select your physical iPhone/iPad (or an arm64 iOS Simulator) and press
   **Cmd+R** to run the app (or **Cmd+U** to run `JuliaSmokeTests`).

## What it verifies

- Read-only app bundle vs writable depot in `Application Support/julia-depot`
- Default `julia_ios_init_with_paths` (no explicit fallback call):
  - `Base.IOS === true`, `Base.USE_GPL_LIBS === false`
  - `Base.JLOptions().compile_enabled == 3` (`--compile=min` interpreter mode)
  - `Base.JLOptions().heap_size_hint > 0` on physical devices (75% of
    `os_proc_available_memory()`)
- `julia_ios_blas_report()` and `julia_ios_ccall_selftest()` (29/29 interpreted
  `ccall` positive and error-reporting cases via libffi, plus clean
  `@cfunction` rejection on device)
- `Sys.CPU_NAME` detection on the real A-series chip
- `SuiteSparse_jll` loading with all five GPL libraries absent
- `Zlib_jll`, `Zstd_jll`, and `LibGit2_jll` (OpenSSL + Apple SecTrust HTTPS)
- `LinearAlgebra` BLAS (`dgemm`) and LAPACK (`lu`) correctness and timing
- Writable depot file creation inside `first(DEPOT_PATH)`
