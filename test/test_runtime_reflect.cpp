#include "test/test_assertions.h"
#include "engine/core/reflect/runtime_registry.h"
#include <cereal/external/rapidjson/document.h>

namespace json = CEREAL_RAPIDJSON_NAMESPACE;

struct RuntimeTestStats {
    int frame = 0;
    int value = 0;
};

class RuntimeTestComponent : public Component {
    CLASS_DEF(RuntimeTestComponent, Component)
public:
    int health = 100;
    std::vector<int> history{1, 2};
};

struct RuntimeTestObject {
    mutable int samples = 0;
    mutable int expensive_reads = 0;
    mutable int sync_reads = 0;
    std::vector<int> numbers{10, 20};
    std::vector<ComponentPtr> components;

    RuntimeTestStats stats() const { const auto sample = ++samples; return {sample, sample}; }
    int expensive() const { return ++expensive_reads; }
    int gpu_sync() const { return ++sync_reads; }
};

namespace reflect {
template <> struct Reflection<RuntimeTestStats> {
    static constexpr std::string_view name = "RuntimeTestStats";
    static constexpr auto properties = std::tuple{
        prop("frame", &RuntimeTestStats::frame),
        prop("value", &RuntimeTestStats::value, Metric{}, Category{"Test"})
    };
};

template <> struct Reflection<RuntimeTestObject> {
    static constexpr std::string_view name = "RuntimeTestObject";
    static constexpr auto properties = std::tuple{
        readonly("stats", &RuntimeTestObject::stats),
        readonly("expensive", &RuntimeTestObject::expensive, Expensive{}),
        readonly("gpu_sync", &RuntimeTestObject::gpu_sync, GpuSync{}),
        prop("numbers", &RuntimeTestObject::numbers),
        prop("components", &RuntimeTestObject::components)
    };
};
} // namespace reflect

TEST_CASE("Runtime reflection reads live objects without a base class", "[runtime_reflect]") {
    Registry::add<RuntimeTestComponent>("RuntimeTestComponent")
        .member("health", &RuntimeTestComponent::health)
        .member("history", &RuntimeTestComponent::history);
    RuntimeTestObject object;
    auto component = std::make_unique<RuntimeTestComponent>();
    component->health = 73;
    object.components.push_back(std::move(component));
    RuntimeObjectRegistry registry;
    registry.bind("object", &object);

    const auto get = [&](std::string_view request) {
        auto response = registry.handle(request, 42);
        json::Document result;
        result.Parse(response.data(), response.size());
        REQUIRE_FALSE(result.HasParseError());
        REQUIRE(result.IsObject());
        return result;
    };

    auto result = get(R"({"method":"get","paths":["object.stats.frame","object.stats.value","object.numbers[1]","object.components[RuntimeTestComponent].health"]})");
    REQUIRE(result.HasMember("result"));
    CHECK(result["sampled_frame_id"].GetUint64() == 42);
    CHECK(result["result"]["object.stats.frame"].GetInt() == 1);
    CHECK(result["result"]["object.stats.value"].GetInt() == 1);
    CHECK(object.samples == 1);
    CHECK(result["result"]["object.numbers[1]"].GetInt() == 20);
    CHECK(result["result"]["object.components[RuntimeTestComponent].health"].GetInt() == 73);

    result = get(R"({"method":"inspect","path":"object"})");
    CHECK(result["result"]["properties"]["expensive"]["cost"].GetString() == std::string("expensive"));
    CHECK_FALSE(result["result"]["properties"]["expensive"].HasMember("value"));
    CHECK_FALSE(result["result"]["properties"]["gpu_sync"].HasMember("value"));
    CHECK(object.expensive_reads == 0);
    CHECK(object.sync_reads == 0);

    result = get(R"({"method":"inspect","path":"object.components[RuntimeTestComponent]"})");
    CHECK(result["result"]["properties"]["health"]["value"].GetInt() == 73);
    CHECK_FALSE(result["result"]["properties"]["history"].HasMember("value"));

    result = get(R"({"method":"get","paths":["object.expensive","object.gpu_sync","object.numbers[5]"]})");
    CHECK(result["result"]["object.expensive"].GetInt() == 1);
    CHECK(result["result"]["object.gpu_sync"].HasMember("error"));
    CHECK(result["result"]["object.numbers[5]"].HasMember("error"));
    CHECK(object.sync_reads == 0);

    result = get(R"({"method":"query","tag":"Metric","category":"Test"})");
    REQUIRE(result["result"].HasMember("object.stats.value"));
    CHECK(result["result"]["object.stats.value"]["metric"].GetBool());
}
