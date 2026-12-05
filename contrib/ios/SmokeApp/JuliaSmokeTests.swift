import XCTest

final class JuliaSmokeTests: XCTestCase {
    func testJuliaIOSSmokeSuite() async throws {
        let report = await JuliaSmokeRunner.runAll()
        for check in report.checks {
            XCTAssertTrue(check.passed, "\(check.name): \(check.detail)")
        }
        XCTAssertTrue(report.allPassed, "Smoke suite failed:\n\(report.log)")
    }
}
