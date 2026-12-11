import Foundation

public enum MemoryEstimateConfidence: String, Sendable, Hashable, Codable {
    case high
    case medium
    case low
}

/// Metadata-only memory estimate. `persistentBytes` is the best-effort sum of
/// model/projector weights and persistent cache state. `recommendedCapacityBytes`
/// adds a heuristic runtime overhead for compute buffers and allocator slack.
public struct MemoryEstimate: Sendable, Hashable, Codable {
    /// Resident weights. Excludes `hostExpertBytes`.
    public var modelBytes: UInt64
    public var projectorBytes: UInt64
    public var kvCacheBytes: UInt64
    public var mtpBytes: UInt64
    /// MoE experts kept in host memory and read through the page cache of the
    /// mmap'd model file. Not in `persistentBytes`: the system can reclaim
    /// these pages, and the model can be larger than the RAM.
    public var hostExpertBytes: UInt64
    /// Device cache for the host experts (`moe.cache_mib`).
    public var moeCacheBytes: UInt64
    public var runtimeOverheadBytes: UInt64
    public var persistentBytes: UInt64
    public var recommendedCapacityBytes: UInt64
    public var effectiveContextSize: UInt32
    public var confidence: MemoryEstimateConfidence
    public var warnings: [String]

    public init(modelBytes: UInt64,
                projectorBytes: UInt64,
                kvCacheBytes: UInt64,
                mtpBytes: UInt64,
                hostExpertBytes: UInt64 = 0,
                moeCacheBytes: UInt64 = 0,
                runtimeOverheadBytes: UInt64,
                effectiveContextSize: UInt32,
                confidence: MemoryEstimateConfidence,
                warnings: [String]) {
        self.modelBytes = modelBytes
        self.projectorBytes = projectorBytes
        self.kvCacheBytes = kvCacheBytes
        self.mtpBytes = mtpBytes
        self.hostExpertBytes = hostExpertBytes
        self.moeCacheBytes = moeCacheBytes
        self.runtimeOverheadBytes = runtimeOverheadBytes
        self.persistentBytes = modelBytes + projectorBytes + kvCacheBytes + mtpBytes + moeCacheBytes
        self.recommendedCapacityBytes = self.persistentBytes + runtimeOverheadBytes
        self.effectiveContextSize = effectiveContextSize
        self.confidence = confidence
        self.warnings = warnings
    }

    private enum CodingKeys: String, CodingKey {
        case modelBytes, projectorBytes, kvCacheBytes, mtpBytes, hostExpertBytes, moeCacheBytes
        case runtimeOverheadBytes, persistentBytes, recommendedCapacityBytes
        case effectiveContextSize, confidence, warnings
    }

    public init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        modelBytes               = try c.decode(UInt64.self, forKey: .modelBytes)
        projectorBytes           = try c.decode(UInt64.self, forKey: .projectorBytes)
        kvCacheBytes             = try c.decode(UInt64.self, forKey: .kvCacheBytes)
        mtpBytes                 = try c.decode(UInt64.self, forKey: .mtpBytes)
        hostExpertBytes          = try c.decodeIfPresent(UInt64.self, forKey: .hostExpertBytes) ?? 0
        moeCacheBytes            = try c.decodeIfPresent(UInt64.self, forKey: .moeCacheBytes) ?? 0
        runtimeOverheadBytes     = try c.decode(UInt64.self, forKey: .runtimeOverheadBytes)
        persistentBytes          = try c.decode(UInt64.self, forKey: .persistentBytes)
        recommendedCapacityBytes = try c.decode(UInt64.self, forKey: .recommendedCapacityBytes)
        effectiveContextSize     = try c.decode(UInt32.self, forKey: .effectiveContextSize)
        confidence               = try c.decode(MemoryEstimateConfidence.self, forKey: .confidence)
        warnings                 = try c.decode([String].self, forKey: .warnings)
    }
}
