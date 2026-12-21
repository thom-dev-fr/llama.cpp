import Foundation
import Testing
@testable import LlamaEngine

struct ModelInfoTests {
    @Test func knowsTheArchitecturesOfThisBuild() {
        #expect(LlamaEngine.supportsArchitecture("llama"))
        #expect(LlamaEngine.supportsArchitecture("lfm3"))
        #expect(!LlamaEngine.supportsArchitecture("not-an-architecture"))
        #expect(!LlamaEngine.supportsArchitecture(""))
    }

    @Test func decodesMissingModelInfoFieldsDefensively() throws {
        let data = Data("{}".utf8)

        let info = try JSONDecoder().decode(ModelInfo.self, from: data)

        #expect(info.architecture == "")
        #expect(info.metadata.fileSize == 0)
        #expect(!info.capabilities.hasAnyCapability)
        #expect(info.capabilities.supportsReasoningToggle == nil)
        #expect(info.projector == nil)
    }

    @Test func preservesKnownReasoningToggleSupport() throws {
        let capabilities = ModelCapabilities(
            supportsReasoning: true,
            supportsReasoningToggle: false
        )

        let data = try JSONEncoder().encode(capabilities)
        let decoded = try JSONDecoder().decode(ModelCapabilities.self, from: data)

        #expect(decoded.supportsReasoning)
        #expect(decoded.supportsReasoningToggle == false)
    }

    @Test func estimatesMemoryFromCompleteMetadata() {
        let info = ModelInfo(
            capabilities: ModelCapabilities(),
            metadata: GGUFFileInfo(
                blockCount: 2,
                embeddingLength: 128,
                contextLength: 1024,
                attentionHeadCount: 4,
                attentionHeadCountKV: 2,
                attentionKeyLength: 32,
                attentionValueLength: 32,
                fileSize: 1_000
            )
        )

        let estimate = info.estimatedMemoryUsage(
            parameters: MemoryEstimateParameters(
                contextSize: 1000,
                kvCacheType: .f16,
                includeProjector: false
            )
        )

        #expect(estimate.modelBytes == 1_000)
        #expect(estimate.projectorBytes == 0)
        #expect(estimate.effectiveContextSize == 1024)
        #expect(estimate.kvCacheBytes == 524_288)
        #expect(estimate.confidence == .high)
    }

    @Test func estimatesMissingMetadataWithLowConfidence() {
        let info = ModelInfo(metadata: GGUFFileInfo(fileSize: 42))

        let estimate = info.estimatedMemoryUsage(
            parameters: MemoryEstimateParameters(contextSize: 0, kvCacheType: .f16)
        )

        #expect(estimate.modelBytes == 42)
        #expect(estimate.kvCacheBytes == 0)
        #expect(estimate.effectiveContextSize == 4096)
        #expect(estimate.confidence == .low)
        #expect(estimate.warnings.contains { $0.contains("context_length is missing") })
        #expect(estimate.warnings.contains { $0.contains("block_count is missing") })
    }

    private static let mib: UInt64 = 1024 * 1024

    private static func moeInfo() -> ModelInfo {
        ModelInfo(metadata: GGUFFileInfo(
            blockCount: 4,
            embeddingLength: 128,
            contextLength: 1024,
            attentionHeadCount: 4,
            attentionHeadCountKV: 2,
            attentionKeyLength: 32,
            attentionValueLength: 32,
            expertCount: 8,
            expertUsedCount: 2,
            expertTensorBytes: 800 * mib,
            fileSize: 1000 * mib
        ))
    }

    private static func moeConfig(_ extraJSON: String?, useMMap: Bool = true) -> ModelConfig {
        ModelConfig(modelPath: URL(fileURLWithPath: "/tmp/model.gguf"),
                    contextSize: 1024,
                    useMMap: useMMap,
                    extraJSON: extraJSON)
    }

    @Test func readsMoESettingsFromExtraJSON() {
        let parameters = MemoryEstimateParameters(config: Self.moeConfig(
            #"{"mtp": {"n_max": 5}, "moe": {"cpu_moe": true, "n_cpu_moe": 2, "cache_mib": 100}}"#,
            useMMap: false
        ))

        #expect(parameters.mtpDraftNMax == 5)
        #expect(parameters.cpuMoE)
        #expect(parameters.nCPUMoE == 2)
        #expect(parameters.moeCacheMiB == 100)
        #expect(!parameters.useMMap)
    }

    @Test func excludesMmappedHostExpertsAndAddsTheMoECache() {
        let estimate = Self.moeInfo().estimatedMemoryUsage(
            config: Self.moeConfig(#"{"moe": {"cpu_moe": true, "cache_mib": 100}}"#)
        )

        #expect(estimate.hostExpertBytes == 800 * Self.mib)
        #expect(estimate.modelBytes == 200 * Self.mib)
        #expect(estimate.moeCacheBytes == 100 * Self.mib)
        #expect(estimate.persistentBytes == estimate.modelBytes + estimate.kvCacheBytes + estimate.moeCacheBytes)
    }

    @Test func countsTheHostExpertsOfTheFirstLayers() {
        let estimate = Self.moeInfo().estimatedMemoryUsage(
            config: Self.moeConfig(#"{"moe": {"n_cpu_moe": 1, "cache_mib": 1000}}"#)
        )

        #expect(estimate.hostExpertBytes == 200 * Self.mib)
        #expect(estimate.modelBytes == 800 * Self.mib)
        #expect(estimate.moeCacheBytes == 200 * Self.mib)
        #expect(estimate.confidence == .medium)
    }

    @Test func keepsTheHostExpertsInRAMWithoutMmap() {
        let estimate = Self.moeInfo().estimatedMemoryUsage(
            config: Self.moeConfig(#"{"moe": {"cpu_moe": true, "cache_mib": 100}}"#, useMMap: false)
        )

        #expect(estimate.hostExpertBytes == 0)
        #expect(estimate.modelBytes == 1000 * Self.mib)
        #expect(estimate.moeCacheBytes == 100 * Self.mib)
    }

    @Test func warnsAboutAMoECacheThatCannotWork() {
        let dense = ModelInfo(metadata: GGUFFileInfo(blockCount: 4, embeddingLength: 128, contextLength: 1024,
                                                attentionHeadCount: 4, attentionHeadCountKV: 2,
                                                attentionKeyLength: 32, attentionValueLength: 32,
                                                fileSize: 1000 * Self.mib))
        let denseEstimate = dense.estimatedMemoryUsage(config: Self.moeConfig(#"{"moe": {"cache_mib": 100}}"#))
        #expect(denseEstimate.moeCacheBytes == 0)
        #expect(denseEstimate.confidence == .low)
        #expect(denseEstimate.warnings.contains { $0.contains("not a MoE model") })

        let deviceExperts = Self.moeInfo().estimatedMemoryUsage(config: Self.moeConfig(#"{"moe": {"cache_mib": 100}}"#))
        #expect(deviceExperts.moeCacheBytes == 0)
        #expect(deviceExperts.modelBytes == 1000 * Self.mib)
        #expect(deviceExperts.warnings.contains { $0.contains("MoE cache is disabled") })
    }

    @Test func decodesAMemoryEstimateWithoutMoEFields() throws {
        let estimate = MemoryEstimate(modelBytes: 1, projectorBytes: 2, kvCacheBytes: 3, mtpBytes: 4,
                                      runtimeOverheadBytes: 5, effectiveContextSize: 6,
                                      confidence: .high, warnings: [])
        var object = try #require(JSONSerialization.jsonObject(with: JSONEncoder().encode(estimate)) as? [String: Any])
        object["hostExpertBytes"] = nil
        object["moeCacheBytes"] = nil

        let decoded = try JSONDecoder().decode(MemoryEstimate.self, from: JSONSerialization.data(withJSONObject: object))

        #expect(decoded == estimate)
    }

    @Test func decodesMemoryEstimateParametersWithoutMoEFields() throws {
        let data = Data(#"{"contextSize": 0, "parallelSlots": 1, "kvCacheType": 1, "includeProjector": false, "flashAttention": false, "enableMTP": false, "mtpDraftNMax": 3}"#.utf8)

        let decoded = try JSONDecoder().decode(MemoryEstimateParameters.self, from: data)

        #expect(decoded == MemoryEstimateParameters(contextSize: 0, kvCacheType: .f16, includeProjector: false))
    }

    @Test func decodesEngineCapabilitiesDocument() throws {
        let json = #"""
        {
          "schema_version": 1,
          "future_section": {"x": 1},
          "chat_template": {
            "source": "override",
            "supports_tool_calls": true,
            "supports_reasoning": true,
            "supports_reasoning_toggle": null,
            "reasoning_effort_levels": ["low", "high", "ultra"],
            "future_flag": true
          }
        }
        """#

        let caps = try EngineCapabilities(json: json)

        #expect(caps.schemaVersion == 1)
        #expect(caps.chatTemplate?.source == "override")
        #expect(caps.chatTemplate?.supportsToolCalls == true)
        #expect(caps.chatTemplate?.supportsReasoningToggle == nil)
        #expect(caps.chatTemplate?.supportsSystemRole == nil)
        #expect(caps.chatTemplate?.reasoningEffortLevels == ["low", "high", "ultra"])
        #expect(caps.rawJSON.contains("future_section"))
    }

    @Test func distinguishesUnknownAndEmptyEffortLevels() throws {
        let unknown = try EngineCapabilities(json: #"{"schema_version":1,"chat_template":{"reasoning_effort_levels":null}}"#)
        let empty = try EngineCapabilities(json: #"{"schema_version":1,"chat_template":{"reasoning_effort_levels":[]}}"#)
        let failed = try EngineCapabilities(json: #"{"schema_version":1,"chat_template":null,"chat_template_error":"bad"}"#)

        #expect(unknown.chatTemplate?.reasoningEffortLevels == nil)
        #expect(empty.chatTemplate?.reasoningEffortLevels == [])
        #expect(failed.chatTemplate == nil)
        #expect(failed.chatTemplateError == "bad")
    }

    @Test func modelCapabilitiesKeepEffortLevelsOptional() throws {
        let old = try JSONDecoder().decode(ModelCapabilities.self, from: Data(#"{"supportsReasoning":true}"#.utf8))
        #expect(old.reasoningEffortLevels == nil)

        let caps = ModelCapabilities(supportsReasoning: true, reasoningEffortLevels: ["max"])
        let decoded = try JSONDecoder().decode(ModelCapabilities.self, from: JSONEncoder().encode(caps))
        #expect(decoded.reasoningEffortLevels == ["max"])
    }

    @Test func decodesNativeMemoryReport() throws {
        let json = #"""
        {
          "schema_version": 1, "source": "native",
          "effective": {"n_ctx": 4096, "n_ctx_train": 32768, "type_k": "f16", "gpu_layers": -1, "future": 1},
          "rows": [
            {"kind": "device", "name": "MTL0", "model_bytes": 6442450944, "context_bytes": 1073741824,
             "compute_bytes": 1, "device_total_bytes": 34359738368, "device_free_bytes": 0},
            {"kind": "something_new", "name": "X", "model_bytes": 1, "context_bytes": 0, "compute_bytes": 0}
          ],
          "required_bytes": {"model": 6442450945, "context": 1073741824, "compute": 1, "total": 7516192770},
          "coverage": {"model": true, "context": true, "projector": false, "mtp_draft": true},
          "complete": false,
          "warnings": ["the multimodal projector is not measured"]
        }
        """#

        let report = try NativeMemoryReport(json: json)

        #expect(report.effective.contextSize == 4096)
        #expect(report.effective.batchSize == nil)
        #expect(report.effective.moeCacheBytes == nil)
        #expect(report.rows[0].kind == .device)
        #expect(report.rows[0].totalBytes == 7_516_192_769)
        #expect(report.rows[0].deviceTotalBytes == 34_359_738_368)
        #expect(report.rows[1].kind == .unknown)
        #expect(report.requiredBytes.total == 7_516_192_770)
        #expect(!report.isComplete)
        #expect(!report.coverage.projector)
        #expect(report.requiredBytes.projector == 0)
        #expect(report.requiredBytes.mtpDraft == 0)
    }

    @Test func decodesMoEPlacementBeforeAndAfterLoading() throws {
        let fields = #""moe_cache_allocated_bytes":100,"moe_mapped_expert_bytes":4096,"moe_cached_layers":12"#
        let caps = try EngineCapabilities(json: "{\(fields)}")
        let effective = try JSONDecoder().decode(NativeMemoryReport.Effective.self,
            from: Data("{\"n_ctx\":8192,\"moe_cache_bytes\":128,\(fields)}".utf8))
        #expect(effective.moeCacheBytes == 128)
        #expect(effective.moeCacheAllocatedBytes == 100)
        #expect(effective.moeMappedExpertBytes == 4096)
        #expect(effective.moeCachedLayers == 12)
        #expect(caps.moeCacheAllocatedBytes == effective.moeCacheAllocatedBytes)
        #expect(caps.moeMappedExpertBytes == effective.moeMappedExpertBytes)
        #expect(caps.moeCachedLayers == effective.moeCachedLayers)
        #expect(caps.moeCacheStats == nil)
        #expect(try EngineCapabilities(json: "{}").moeMappedExpertBytes == nil)
    }

    @Test func decodesLiveMoECacheStats() throws {
        let caps = try EngineCapabilities(json: #"{"moe_cache_stats":{"hits":6,"misses":2,"uploaded_bytes":8589934592,"direct_io_bytes":4294967296,"direct_io":false}}"#)
        let stats = try #require(caps.moeCacheStats)
        #expect(stats.hitRate == 0.75)
        #expect(stats.uploadedBytes == 8_589_934_592)
        #expect(stats.directIOBytes == 4_294_967_296)
        #expect(stats.directIO == false)
        let empty = try EngineCapabilities(json: #"{"moe_cache_stats":{"hits":0,"misses":0}}"#)
        #expect(empty.moeCacheStats?.hitRate == nil)
        #expect(empty.moeCacheStats?.directIO == nil)
    }

    @Test(.enabled(if: ProcessInfo.processInfo.environment["LLAMA_ENGINE_TEST_MOE_MODEL"] != nil))
    func moeCacheCountersAdvanceAfterGeneration() async throws {
        let path = try #require(ProcessInfo.processInfo.environment["LLAMA_ENGINE_TEST_MOE_MODEL"])
        let engine = LlamaEngine()
        try await engine.load(ModelConfig(modelPath: URL(fileURLWithPath: path), contextSize: 256,
            extraJSON: #"{"fit_params":false,"moe":{"cpu_moe":true,"stream":true,"cache_mib":16}}"#))
        let before = try await engine.capabilities()
        let initial = try #require(before.moeCacheStats)
        _ = try await engine.chatCompletion(requestJSON: #"{"messages":[{"role":"user","content":"Once upon a time"}],"max_tokens":12}"#)
        let after = try await engine.capabilities()
        let current = try #require(after.moeCacheStats)
        let previousLookups = try #require(initial.hits) + #require(initial.misses)
        let lookups = try #require(current.hits) + #require(current.misses)
        #expect(lookups > previousLookups)
        #expect(current.hitRate != nil)
        #expect(try #require(current.uploadedBytes) > 0)
        if current.directIO == true {
            #expect(try #require(current.directIOBytes) > 0)
        } else {
            #expect(current.directIOBytes == 0)
        }
        #expect(after.moeCacheAllocatedBytes == before.moeCacheAllocatedBytes)
        try await engine.pause()
        try await engine.resume()
        let resumed = try await engine.capabilities()
        #expect(resumed.moeCacheStats == initial)
        try await engine.unload()
    }

    @Test func decodesMeasuredProjectorAndMTPDraft() throws {
        let json = #"""
        {
          "schema_version": 2, "source": "native",
          "effective": {"n_ctx": 4096, "moe_cache_bytes": 128},
          "rows": [{"kind": "device", "name": "MTL0", "model_bytes": 1000, "context_bytes": 200, "compute_bytes": 30}],
          "required_bytes": {"model": 1000, "context": 200, "compute": 30, "projector": 400, "mtp_draft": 50, "total": 1680},
          "coverage": {"model": true, "context": true, "projector": true, "mtp_draft": true},
          "complete": true,
          "warnings": []
        }
        """#

        let report = try NativeMemoryReport(json: json)

        #expect(report.effective.moeCacheBytes == 128)
        #expect(report.requiredBytes.projector == 400)
        #expect(report.requiredBytes.mtpDraft == 50)
        #expect(report.requiredBytes.total == 1680)
        #expect(report.isComplete)
    }

    @Test func memoryUsageFallsBackOnlyWhenAsked() async throws {
        let config = ModelConfig(modelPath: URL(fileURLWithPath: "/nonexistent/model.gguf"))

        await #expect(throws: LlamaError.self) {
            _ = try await LlamaEngine.memoryUsage(for: config)
        }

        let usage = try await LlamaEngine.memoryUsage(
            for: config,
            fallback: .estimate(ModelInfo(metadata: GGUFFileInfo(fileSize: 42)))
        )
        guard case .estimated(let estimate, let nativeError) = usage else {
            Issue.record("expected an estimate")
            return
        }
        #expect(estimate.modelBytes == 42)
        #expect(!nativeError.isEmpty)
    }

    @Test func decodesRuntimeSections() throws {
        let json = #"""
        {
          "schema_version": 1,
          "chat_template": {"source": "gguf"},
          "model_capabilities": {"chat": true, "input_audio": true, "audio_stream": true,
                                 "realtime_conversation": true, "output_modalities": ["text"],
                                 "voices": ["alice"]},
          "engine_operations": {"chat_completion": true, "audio_input": true, "realtime": false,
                                "speech_generation": true, "future_operation": true}
        }
        """#

        let caps = try EngineCapabilities(json: json)

        #expect(caps.modelCapabilities?.realtimeConversation == true)
        #expect(caps.modelCapabilities?.audioDuplex == nil)
        #expect(try EngineCapabilities(json: #"{"model_capabilities": {"audio_duplex": true}}"#).modelCapabilities?.audioDuplex == true)
        #expect(caps.modelCapabilities?.inputImage == nil)
        #expect(caps.modelCapabilities?.outputModalities == ["text"])
        #expect(caps.modelCapabilities?.voices == ["alice"])
        #expect(caps.engineOperations?.speechGeneration == true)
        #expect(caps.engineOperations?.audioInput == true)
        #expect(caps.engineOperations?.realtime == false)
        #expect(caps.engineOperations?.imageInput == nil)
        #expect(caps.rawJSON.contains("future_operation"))
    }

    @Test func probeDocumentHasNoRuntimeSections() throws {
        let caps = try EngineCapabilities(json: #"{"schema_version":1,"chat_template":{"source":"gguf"}}"#)

        #expect(caps.modelCapabilities == nil)
        #expect(caps.engineOperations == nil)
    }
}
