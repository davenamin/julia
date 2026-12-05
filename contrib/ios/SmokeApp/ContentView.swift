import SwiftUI
#if canImport(UIKit)
import UIKit
#endif

struct ContentView: View {
    @State private var report: SmokeReport?
    @State private var isRunning = false

    var body: some View {
        NavigationStack {
            List {
                if let report {
                    Section("Summary") {
                        Label(
                            report.allPassed ? "All checks passed" : "Some checks failed",
                            systemImage: report.allPassed
                                ? "checkmark.circle.fill"
                                : "xmark.octagon.fill"
                        )
                        .foregroundStyle(report.allPassed ? .green : .red)
                        .font(.headline)
                    }
                    Section("Checks") {
                        ForEach(report.checks) { check in
                            HStack(alignment: .top) {
                                Image(systemName: check.passed ? "checkmark.circle" : "xmark.circle")
                                    .foregroundStyle(check.passed ? .green : .red)
                                VStack(alignment: .leading, spacing: 2) {
                                    Text(check.name).font(.subheadline.weight(.medium))
                                    Text(check.detail)
                                        .font(.caption.monospaced())
                                        .foregroundStyle(.secondary)
                                }
                            }
                        }
                    }
                    Section("Log") {
                        Text(report.log)
                            .font(.caption2.monospaced())
                            .textSelection(.enabled)
                    }
                } else if isRunning {
                    HStack(spacing: 12) {
                        ProgressView()
                        Text("Running Julia iOS smoke suite...")
                    }
                } else {
                    Text("Tap Run to execute the Julia iOS smoke test suite.")
                        .foregroundStyle(.secondary)
                }
            }
            .navigationTitle("Julia iOS Smoke")
            .toolbar {
                ToolbarItem(placement: .primaryAction) {
                    Button("Run") {
                        Task {
                            isRunning = true
                            report = await JuliaSmokeRunner.runAll()
                            isRunning = false
                        }
                    }
                    .disabled(isRunning)
                }
                #if canImport(UIKit)
                if let log = report?.log {
                    ToolbarItem(placement: .secondaryAction) {
                        Button("Copy Log") {
                            UIPasteboard.general.string = log
                        }
                    }
                }
                #endif
            }
            .task {
                if report == nil && !isRunning {
                    isRunning = true
                    report = await JuliaSmokeRunner.runAll()
                    isRunning = false
                }
            }
        }
    }
}
