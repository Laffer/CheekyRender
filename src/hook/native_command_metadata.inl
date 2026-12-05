// Recording calls on a D3D12 command list are serialized by the application.
// Keep its root-binding metadata local to that list instead of serializing
// otherwise independent recording threads on the global history mutex.
// Entries are immutable after publication. Nodes remain stable, including
// across native COM address reuse; each incarnation has its own lifetime token.
void invalidate_bindings(BindingState& state,ID3D12RootSignature* root=nullptr) noexcept {
    state.root=root;state.tables={};state.cbvs={};state.constant_counts={};state.constant_valid={};
    // Root constants are readable only where constant_valid is set. Invalidating
    // their masks avoids clearing 8 KiB of unused backing values per signature
    // change / indirect draw while preserving the F5 completeness checks.
}
struct CommandMetadataEntry {
    ID3D12GraphicsCommandList* command{};
    List* metadata{};
    Life life;
};
constexpr UINT command_metadata_capacity=16384;
std::array<std::atomic<CommandMetadataEntry*>,command_metadata_capacity> command_metadata;
std::vector<std::unique_ptr<CommandMetadataEntry>> command_metadata_entries;
std::atomic<bool> command_metadata_full{};

UINT command_metadata_bucket(const void* ptr) noexcept {
    const auto value=reinterpret_cast<UINT64>(ptr);
    return static_cast<UINT>(((value>>4)^(value>>12))&(command_metadata_capacity-1));
}
void publish_command_metadata_locked(ID3D12GraphicsCommandList* command,List& local) {
    auto entry=std::make_unique<CommandMetadataEntry>();
    entry->command=command;entry->metadata=&local;entry->life=local.life;
    auto bucket=command_metadata_bucket(command);
    for(UINT i=0;i<command_metadata_capacity;++i,bucket=(bucket+1)&(command_metadata_capacity-1)) {
        const auto previous=command_metadata[bucket].load(std::memory_order_relaxed);
        if(!previous || previous->command==command) {
            auto* published=entry.get();command_metadata_entries.push_back(std::move(entry));
            command_metadata[bucket].store(published,std::memory_order_release);return;
        }
    }
    command_metadata_full.store(true,std::memory_order_release);
}
List* list_fast(ID3D12GraphicsCommandList* command) {
    if(!command)return nullptr;
    thread_local std::array<CommandMetadataEntry*,4> cache{};
    thread_local UINT next{};
    for(auto* entry:cache)if(entry && entry->command==command && live(entry->life))return entry->metadata;
    auto bucket=command_metadata_bucket(command);
    for(UINT i=0;i<command_metadata_capacity;++i,bucket=(bucket+1)&(command_metadata_capacity-1)) {
        auto* entry=command_metadata[bucket].load(std::memory_order_acquire);if(!entry)break;
        if(entry->command==command) {
            if(!live(entry->life))return nullptr;
            cache[next++%cache.size()]=entry;return entry->metadata;
        }
    }
    // Registry capacity must never turn into missing binding observations.
    if(command_metadata_full.load(std::memory_order_acquire)) {
        std::lock_guard lock{state.mutex};const auto it=state.lists.find(command);
        if(it!=state.lists.end() && live(it->second.life))return &it->second;
    }
    return nullptr;
}

// Conservative prefilter only. The actual shader, ownership, root signature,
// and resources are still validated under the history mutex at the selected
// dispatch. Reused PSO pointers may create false positives, never selections.
constexpr UINT temporal_pipeline_capacity=4096;
std::array<std::atomic<ID3D12PipelineState*>,temporal_pipeline_capacity> temporal_pipelines;
std::atomic<bool> temporal_pipeline_full{};
void publish_temporal_pipeline_locked(ID3D12PipelineState* pipeline) noexcept {
    auto bucket=command_metadata_bucket(pipeline)&(temporal_pipeline_capacity-1);
    for(UINT i=0;i<temporal_pipeline_capacity;++i,bucket=(bucket+1)&(temporal_pipeline_capacity-1)) {
        const auto existing=temporal_pipelines[bucket].load(std::memory_order_relaxed);
        if(existing==pipeline)return;
        if(!existing){temporal_pipelines[bucket].store(pipeline,std::memory_order_release);return;}
    }
    temporal_pipeline_full.store(true,std::memory_order_release);
}
bool temporal_pipeline_candidate(ID3D12PipelineState* pipeline) noexcept {
    if(!pipeline)return false;
    auto bucket=command_metadata_bucket(pipeline)&(temporal_pipeline_capacity-1);
    for(UINT i=0;i<temporal_pipeline_capacity;++i,bucket=(bucket+1)&(temporal_pipeline_capacity-1)) {
        const auto existing=temporal_pipelines[bucket].load(std::memory_order_acquire);
        if(existing==pipeline)return true;if(!existing)break;
    }
    return temporal_pipeline_full.load(std::memory_order_acquire);
}
