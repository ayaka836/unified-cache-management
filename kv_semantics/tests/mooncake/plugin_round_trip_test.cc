#include <array>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <gtest/gtest.h>
#include <string>
#include <unistd.h>
#include <vector>
#include "device/accelerator_registry.h"
#include "storage/external/external_store_backend.h"
#ifdef KVCLIENT_NIDS_STUB
#include "nids_stub.h"
#endif

namespace mooncake {
namespace {
class SimulatedDevice final : public device::AcceleratorDevice {
public:
    device::AcceleratorVendor Vendor() const override { return device::AcceleratorVendor::kAscend; }
    bool Available(bool) const override { return true; }
    device::PointerInfo QueryPointer(const void* ptr) const override
    {
        return ptr == buffer.data() ? device::PointerInfo{device::MemoryKind::kDevice, 0}
                                    : device::PointerInfo{};
    }
    int32_t CurrentDeviceId() const override { return 0; }
    void SetContext(int32_t) const override {}
    bool Copy(void*, const void*, size_t, device::CopyDirection) const override { return false; }
    PinnedHostBuffer AllocatePinnedHost(size_t) const override { return {}; }
    alignas(512) std::array<char, 2048> buffer{};
};

SimulatedDevice& GetSimulatedDevice()
{
    static SimulatedDevice device;
    static device::AcceleratorDeviceRegistrar registered(device);
    return device;
}

TEST(MooncakePluginTest, ProviderRoundTrip)
{
    auto& bytes = GetSimulatedDevice().buffer;
    alignas(512) std::array<char, 1024> host{};
    auto opened = ExternalStoreBackend::Open(KVCLIENT_MOONCAKE_PLUGIN, KVCLIENT_TEST_CONFIG,
                                             TenantId("tenant"));
    ASSERT_TRUE(opened);
    auto& backend = *opened;
    ASSERT_TRUE(backend->RegisterMemory(bytes.data(), bytes.size(), "*"));
    ASSERT_TRUE(backend->RegisterMemory(host.data(), host.size(), "*"));
    std::memset(bytes.data(), 'a', 512);
    std::memset(bytes.data() + 512, 'b', 512);

    ExternalStoreBackend::TaskOutput output;
    const auto key = std::string("round\0trip", 10) + std::to_string(getpid());
    const std::vector<std::vector<Slice>> sources{
        {{bytes.data(), 512}, {nullptr, 0}, {bytes.data() + 512, 512}},
        {{nullptr, 512}},
        {{nullptr, 0}},
    };
    auto put = backend->BatchPutAsync({key, "invalid", "empty"}, sources);
    ASSERT_TRUE(put);
    auto writes = backend->Wait(*put, output);
    ASSERT_EQ(writes.size(), 3);
    ASSERT_TRUE(writes[0]);
    EXPECT_FALSE(writes[1]);
    EXPECT_FALSE(writes[2]);

    auto exists = backend->BatchExistsAsync({key, "missing"});
    ASSERT_TRUE(exists);
    auto queried = backend->Wait(*exists, output);
    ASSERT_EQ(queried.size(), 2);
    EXPECT_TRUE(queried[0]);
    EXPECT_TRUE(queried[1]);
    EXPECT_EQ(output.exists, (std::vector<uint8_t>{1, 0}));
    EXPECT_EQ(output.object_sizes, (std::vector<size_t>{1024, 0}));

    auto get = backend->BatchGetAsync({key}, {{{host.data(), host.size()}}});
    ASSERT_TRUE(get);
    ASSERT_TRUE(backend->Wait(*get, output).at(0));
    EXPECT_EQ(output.actual_sizes, (std::vector<size_t>{1024}));
    EXPECT_EQ(std::memcmp(bytes.data(), host.data(), host.size()), 0);

    auto ranged = backend->BatchPutRangesAsync({key}, {{{bytes.data(), 512}}}, {{512}});
    ASSERT_TRUE(ranged);
    ASSERT_TRUE(backend->Wait(*ranged, output).at(0));
    auto read = backend->BatchGetRangesAsync(
        {key, key}, {{{bytes.data() + 1536, 512}}, {{bytes.data() + 1024, 512}}}, {{512}, {0}});
    ASSERT_TRUE(read);
    auto ranges = backend->Wait(*read, output);
    ASSERT_EQ(ranges.size(), 2);
    ASSERT_TRUE(ranges[0]);
    ASSERT_TRUE(ranges[1]);
    EXPECT_EQ(output.actual_sizes, (std::vector<size_t>{512, 512}));
    EXPECT_EQ(std::memcmp(bytes.data(), bytes.data() + 1536, 512), 0);

    auto remove = backend->BatchRemoveAsync({key});
    ASSERT_TRUE(remove);
    ASSERT_TRUE(backend->Wait(*remove, output).at(0));
    exists = backend->BatchExistsAsync({key});
    ASSERT_TRUE(exists);
    ASSERT_TRUE(backend->Wait(*exists, output).at(0));
    EXPECT_EQ(output.exists, (std::vector<uint8_t>{0}));
    EXPECT_TRUE(backend->UnregisterMemory(bytes.data()));
    EXPECT_TRUE(backend->UnregisterMemory(host.data()));
}

#ifdef KVCLIENT_NIDS_STUB
TEST(MooncakePluginTest, NidsBackendSkipsHostRegistrationAndChunksLargeBatches)
{
    nids_stub_reset();
    nids_stub_reset_regions();
    auto& bytes = GetSimulatedDevice().buffer;
    alignas(512) std::array<char, 1024> host{};

    const auto confPath =
        std::string(KVCLIENT_TEST_CONFIG) + ".nids." + std::to_string(getpid());
    {
        std::ofstream out(confPath);
        out << "client.backend=nids\n"
            << "client.client_id=mooncake-nids-test\n"
            << "inference.engine=vllm_ascend\n"
            << "nids.main_config_path=/tmp/nids-main.conf\n"
            << "nids.library_path=" << KVCLIENT_NIDS_STUB << "\n"
            << "nids.max_io_count=2\n"
            << "client.namespace_value_sizes=tenant_group0_pp0:1536\n";
    }

    auto opened =
        ExternalStoreBackend::Open(KVCLIENT_MOONCAKE_PLUGIN, confPath, TenantId("tenant"));
    std::remove(confPath.c_str());
    ASSERT_TRUE(opened);
    auto& backend = *opened;

    // Host buffer registration succeeds by skipping NIDS registration while device HBM succeeds.
    ASSERT_TRUE(backend->RegisterMemory(host.data(), host.size(), "*"));
    ASSERT_TRUE(backend->RegisterMemory(bytes.data(), bytes.size(), "*"));

    ExternalStoreBackend::TaskOutput output;
    const std::string key0 = "blk0@group:0@pp_rank:0";
    const std::string key1 = "blk1@group:1@pp_rank:0";
    // 3 device slices exceed nids.max_io_count=2, exercising plugin sub-batch chunking.
    const std::vector<std::vector<Slice>> sources{
        {{bytes.data(), 512}, {bytes.data() + 512, 512}, {bytes.data() + 1024, 512}},
        {{host.data(), 512}},
    };
    auto put = backend->BatchPutAsync({key0, key1}, sources);
    ASSERT_TRUE(put);
    auto writes = backend->Wait(*put, output);
    ASSERT_EQ(writes.size(), 2U);
    EXPECT_TRUE(writes[0]);
    // Unregistered host slice is rejected per-key without breaking device writes.
    EXPECT_FALSE(writes[1]);

    // Simulate NIDS load cache miss (entry status 3 -> ENTRY_KEY_NOT_FOUND -> NOT_FOUND).
    nids_stub_set_entry_status(3);
    auto missRead = backend->BatchGetAsync({key0}, {{{bytes.data(), 512}}});
    ASSERT_TRUE(missRead);
    auto missStatuses = backend->Wait(*missRead, output);
    ASSERT_EQ(missStatuses.size(), 1U);
    ASSERT_FALSE(missStatuses[0]);
    EXPECT_EQ(missStatuses[0].error(), ErrorCode::OBJECT_NOT_FOUND);
    nids_stub_set_entry_status(0);

    EXPECT_TRUE(backend->UnregisterMemory(bytes.data()));
    EXPECT_TRUE(backend->UnregisterMemory(host.data()));
}
#endif
}  // namespace
}  // namespace mooncake
