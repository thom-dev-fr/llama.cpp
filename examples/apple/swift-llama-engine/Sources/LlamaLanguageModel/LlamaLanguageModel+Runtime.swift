import Foundation
import LlamaEngine
#if os(iOS)
import UIKit
#endif

@available(iOS 27.0, macOS 27.0, *)
final class LlamaLanguageModelRuntimeStorage: @unchecked Sendable {
    let runtime: LlamaLanguageModelRuntime
    private let lifecycleObserver: LlamaLanguageModelLifecycleObserver?

    init(configuration: LlamaLanguageModel.Executor.Configuration) {
        let runtime = LlamaLanguageModelRuntime(configuration: configuration)
        self.runtime = runtime
        self.lifecycleObserver = LlamaLanguageModelLifecycleObserver(runtime: runtime)
    }

    deinit {
        let runtime = runtime
        Task {
            await runtime.shutdown()
        }
    }
}

@available(iOS 27.0, macOS 27.0, *)
actor LlamaLanguageModelRuntime {
    private let engine = LlamaEngine()
    private let configuration: LlamaLanguageModel.Executor.Configuration
    private var isBackgrounded = false
    private var pauseTask: Task<Void, Never>?
    private var openingTask: Task<EngineStream, any Error>?
    private var loadTask: Task<Void, any Error>?
    private var isGenerating = false
    private var isShuttingDown = false
    private var lastLoadError: (any Error)?

    init(configuration: LlamaLanguageModel.Executor.Configuration) {
        self.configuration = configuration
    }

    func prewarm() async {
        guard engine.state == .unloaded else { return }
        try? await ensureLoadedOrResumed()
    }

    func beginGeneration(requestJSON: String) async throws -> EngineStream {
        guard !isGenerating else {
            throw LlamaLanguageModelError.concurrentGeneration
        }

        isGenerating = true
        defer { openingTask = nil }
        do {
            try await ensureLoadedOrResumed()
            try Task.checkCancellation()
            guard !isShuttingDown, !isBackgrounded, pauseTask == nil else { throw LlamaError.cancelled }

            let task = Task { [engine] in
                try Task.checkCancellation()
                return try await engine.chatCompletionStream(requestJSON: requestJSON)
            }
            openingTask = task
            let stream = try await task.value
            guard !isShuttingDown, !isBackgrounded, !task.isCancelled, !Task.isCancelled else {
                stream.cancel()
                throw LlamaError.cancelled
            }
            return stream
        } catch {
            isGenerating = false
            throw error
        }
    }

    func endGeneration() {
        isGenerating = false
    }

    func availability() -> LlamaLanguageModel.Availability {
        switch engine.state {
        case .ready:     return .ready
        case .loading:   return .loading
        case .resuming:  return .resuming
        case .pausing:   return .pausing
        case .paused:    return .paused
        case .unloading: return .unloading
        case .unloaded:
            if !modelFilesPresent {
                return .unavailable(.modelFileMissing)
            }
            if lastLoadError != nil {
                return .unavailable(.loadFailed)
            }
            return .available
        }
    }

    func pauseForBackground() async {
        isBackgrounded = true
        if let pauseTask {
            await pauseTask.value
            return
        }

        let task = Task { [loadTask, openingTask, engine] in
            defer { self.pauseTask = nil }
            loadTask?.cancel()
            openingTask?.cancel()
            if engine.state != .unloaded {
                try? await engine.pause()
            }
            // An already scheduled load or stream open can enter native code after pause.
            _ = await loadTask?.result
            _ = await openingTask?.result
            if engine.state == .ready {
                try? await engine.pause()
            }
        }
        pauseTask = task
        await task.value
    }

    func resumeForForeground() async {
        guard !isShuttingDown else { return }
        isBackgrounded = false
        await pauseTask?.value
        if engine.state == .paused {
            try? await ensureLoadedOrResumed()
        }
    }

    func shutdown() async {
        isShuttingDown = true
        await pauseForBackground()
        try? await engine.unload()
    }

    private func ensureLoadedOrResumed() async throws {
        while let pauseTask { await pauseTask.value }
        guard !isShuttingDown, !isBackgrounded else { throw LlamaError.cancelled }
        if let loadTask {
            return try await loadTask.value
        }
        if engine.state == .ready { return }

        let task = Task {
            defer { self.loadTask = nil }
            do {
                try Task.checkCancellation()
                if engine.state == .paused {
                    try await engine.resume()
                } else {
                    try await engine.load(configuration.configuration)
                }
                try Task.checkCancellation()
                lastLoadError = nil
            } catch {
                if !Task.isCancelled { lastLoadError = error }
                throw error
            }
        }
        loadTask = task
        try await task.value
    }

    private var modelFilesPresent: Bool {
        let fileManager = FileManager.default
        let modelConfiguration = configuration.configuration
        guard fileManager.fileExists(atPath: modelConfiguration.modelPath.path) else {
            return false
        }
        if let projectorPath = modelConfiguration.mtmdProjectorPath {
            guard fileManager.fileExists(atPath: projectorPath.path) else {
                return false
            }
        }
        return true
    }
}

@available(iOS 27.0, macOS 27.0, *)
private final class LlamaLanguageModelLifecycleObserver: @unchecked Sendable {
    private let runtime: LlamaLanguageModelRuntime

    #if os(iOS)
    private var backgroundObserver: NSObjectProtocol?
    private var foregroundObserver: NSObjectProtocol?
    #endif

    init(runtime: LlamaLanguageModelRuntime) {
        self.runtime = runtime

        #if os(iOS)
        backgroundObserver = NotificationCenter.default.addObserver(
            forName: UIApplication.didEnterBackgroundNotification,
            object: nil,
            queue: nil
        ) { [runtime] _ in
            Task { await runtime.pauseForBackground() }
        }

        foregroundObserver = NotificationCenter.default.addObserver(
            forName: UIApplication.willEnterForegroundNotification,
            object: nil,
            queue: nil
        ) { [runtime] _ in
            Task { await runtime.resumeForForeground() }
        }
        #endif
    }

    deinit {
        #if os(iOS)
        if let backgroundObserver {
            NotificationCenter.default.removeObserver(backgroundObserver)
        }
        if let foregroundObserver {
            NotificationCenter.default.removeObserver(foregroundObserver)
        }
        #endif
    }
}
