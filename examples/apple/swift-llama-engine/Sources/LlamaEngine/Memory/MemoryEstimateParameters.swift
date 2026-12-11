import Foundation

/// Inputs used by the metadata-only memory estimator. Prefer
/// `ModelInfo.estimatedMemoryUsage(config:)` when a full `ModelConfig` is
/// available.
public struct MemoryEstimateParameters: Sendable, Hashable, Codable {
    public var contextSize: Int
    public var parallelSlots: Int
    public var kvCacheType: ModelConfig.KVCacheType
    public var includeProjector: Bool
    public var flashAttention: Bool
    public var enableMTP: Bool
    public var mtpDraftNMax: Int
    /// The weights are mmap'd from the model file (`ModelConfig.useMMap`).
    public var useMMap: Bool
    /// `moe.cpu_moe`: all the MoE experts stay in host memory.
    public var cpuMoE: Bool
    /// `moe.n_cpu_moe`: the MoE experts of the first N layers stay in host memory.
    public var nCPUMoE: Int
    /// `moe.cache_mib`: device cache for the experts kept in host memory.
    public var moeCacheMiB: Int

    public init(contextSize: Int,
                parallelSlots: Int = 1,
                kvCacheType: ModelConfig.KVCacheType,
                includeProjector: Bool = true,
                flashAttention: Bool = false,
                enableMTP: Bool = false,
                mtpDraftNMax: Int = 3,
                useMMap: Bool = true,
                cpuMoE: Bool = false,
                nCPUMoE: Int = 0,
                moeCacheMiB: Int = 0) {
        self.contextSize = contextSize
        self.parallelSlots = max(1, parallelSlots)
        self.kvCacheType = kvCacheType
        self.includeProjector = includeProjector
        self.flashAttention = flashAttention
        self.enableMTP = enableMTP
        self.mtpDraftNMax = max(1, mtpDraftNMax)
        self.useMMap = useMMap
        self.cpuMoE = cpuMoE
        self.nCPUMoE = max(0, nCPUMoE)
        self.moeCacheMiB = max(0, moeCacheMiB)
    }

    public init(config: ModelConfig, includeProjector: Bool? = nil) {
        let extra = Self.extraObject(config.extraJSON)
        let mtp = extra?["mtp"] as? [String: Any]
        let moe = extra?["moe"] as? [String: Any]
        self.init(
            contextSize: Int(config.contextSize),
            parallelSlots: Int(config.parallelSlots),
            kvCacheType: config.kvCacheType,
            includeProjector: includeProjector ?? (config.mtmdProjectorPath != nil),
            flashAttention: config.flashAttention,
            enableMTP: config.enableMTP,
            mtpDraftNMax: mtp?["n_max"] as? Int ?? 3,
            useMMap: config.useMMap,
            cpuMoE: moe?["cpu_moe"] as? Bool ?? false,
            nCPUMoE: moe?["n_cpu_moe"] as? Int ?? 0,
            moeCacheMiB: moe?["cache_mib"] as? Int ?? 0
        )
    }

    private static func extraObject(_ extraJSON: String?) -> [String: Any]? {
        guard let extraJSON,
              let data = extraJSON.data(using: .utf8) else { return nil }
        return try? JSONSerialization.jsonObject(with: data) as? [String: Any]
    }

    private enum CodingKeys: String, CodingKey {
        case contextSize, parallelSlots, kvCacheType, includeProjector, flashAttention
        case enableMTP, mtpDraftNMax, useMMap, cpuMoE, nCPUMoE, moeCacheMiB
    }

    public init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        self.init(
            contextSize:      try c.decode(Int.self, forKey: .contextSize),
            parallelSlots:    try c.decode(Int.self, forKey: .parallelSlots),
            kvCacheType:      try c.decode(ModelConfig.KVCacheType.self, forKey: .kvCacheType),
            includeProjector: try c.decode(Bool.self, forKey: .includeProjector),
            flashAttention:   try c.decode(Bool.self, forKey: .flashAttention),
            enableMTP:        try c.decode(Bool.self, forKey: .enableMTP),
            mtpDraftNMax:     try c.decode(Int.self, forKey: .mtpDraftNMax),
            useMMap:          try c.decodeIfPresent(Bool.self, forKey: .useMMap) ?? true,
            cpuMoE:           try c.decodeIfPresent(Bool.self, forKey: .cpuMoE) ?? false,
            nCPUMoE:          try c.decodeIfPresent(Int.self, forKey: .nCPUMoE) ?? 0,
            moeCacheMiB:      try c.decodeIfPresent(Int.self, forKey: .moeCacheMiB) ?? 0
        )
    }
}
