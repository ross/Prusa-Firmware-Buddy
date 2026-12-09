#include <catch2/catch_test_macros.hpp>

#include <test_utils/formatters.hpp>
#include <feature/openprinttag/filament_usage_tracker/filament_usage_tracker.hpp>
#include <feature/openprinttag/detail/requests_base.hpp>
#include <feature/openprinttag/requests_read.hpp>
#include <feature/filament_tracker/filament_tracker.hpp>
#include <filament.hpp>
#include <freertos/timing.hpp>
#include <set>
#include <utils/byte_utils.hpp>

using namespace buddy;
using namespace buddy::openprinttag;

using Items = std::vector<uint8_t>;

using VirtualExtension = VirtualToolIndexExtension;
using PhysicalExtension = PhysicalToolIndexExtension;
using GcodeExtension = GcodeToolIndexExtension;

std::set<uint8_t> enabled_physical_tools;
std::set<uint8_t> enabled_virtual_tools;

template <>
bool PhysicalToolIndex::is_enabled() const {
    const auto &self = static_cast<const PhysicalToolIndex &>(*this);
    return enabled_physical_tools.contains(self.to_raw());
}

template <>
bool VirtualToolIndex::is_enabled() const {
    const auto &self = static_cast<const VirtualToolIndex &>(*this);
    return enabled_virtual_tools.contains(self.to_raw());
}

namespace std {
inline ostream &operator<<(ostream &os, VirtualToolIndex o) {
    os << "tool(" << (int)o.to_raw() << ")";
    return os;
}

} // namespace std

inline VirtualToolIndex tool(uint8_t i) {
    return VirtualToolIndex::from_raw(i);
}

inline ToolTag tag(uint8_t i) {
    // +1 to avoid 0b0 which is no_tag_hash
    return ToolTag { tool(i), ToolTag::UIDHash(i + 1) };
}

std::unordered_map<uint8_t, ToolTag> assigned_tags;
std::unordered_map<uint8_t, FilamentType> loaded_filaments;

PhysicalToolIndex VirtualExtension::to_physical() const {
    const auto &self = static_cast<const VirtualToolIndex &>(*this);
    return PhysicalToolIndex::from_raw(self.to_raw() % PhysicalToolIndex::count);
}

FilamentType FilamentType::for_tool(std::variant<VirtualToolIndex, NoTool> tool) {
    const auto *virtual_tool = std::get_if<VirtualToolIndex>(&tool);
    if (!virtual_tool) {
        return FilamentType::none;
    }
    auto it = loaded_filaments.find(virtual_tool->to_raw());
    return (it != loaded_filaments.end()) ? it->second : FilamentType::none;
}

namespace buddy::openprinttag {

class FilamentUsageTrackerTester {

public:
    VirtualToolIndex current_tool() {
        return instance.current_tool_;
    }

private:
    FilamentUsageTracker &instance = filament_usage_tracker();
};

FilamentUsageTrackerTester tester;

} // namespace buddy::openprinttag

void Request::issue() {
}

std::optional<ToolTag> ToolTag::for_tool_assigned(VirtualToolIndex tool) {
    auto it = assigned_tags.find(tool.to_raw());
    if (it != assigned_tags.end()) {
        return it->second;
    } else {
        return std::nullopt;
    }
}

std::optional<ToolTag> ToolTag::for_tool_ephemeral(VirtualToolIndex tool) {
    return for_tool_assigned(tool);
}

/// Does one step for all tools
void step_tracker() {
    const auto old_jobs = executed_job_count;

    auto prev_tool = tester.current_tool();
    size_t steps = 0;

    do {
        prev_tool = tester.current_tool();
        steps++;

        freertos::millis_val += FilamentUsageTracker::step_limiter_interval_ms;
        filament_usage_tracker().step();

    } while (tester.current_tool() == prev_tool || tester.current_tool() != VirtualToolIndex::from_raw(0));

    // step() should have serviced each tool by one step, except when there was an async job issued
    CHECK(steps == VirtualToolIndex::count + (executed_job_count - old_jobs));
}

TEST_CASE("buddy::openprinttag::filament_usage_tracker") {
    auto &tracker = filament_usage_tracker();

    // Test that this does nothing
    step_tracker();
    for (VirtualToolIndex tool : VirtualToolIndex::all()) {
        CHECK(!tracker.is_tracking(tool));
    }

    assigned_tags.emplace(0, tag(0));

    const float full_length = 1000;
    const float full_weight = 500;
    const float pre_consumed_weight = 10;
    stub_data[tag(0).field(MainField::nominal_full_length)] = full_length;
    stub_data[tag(0).field(MainField::actual_netto_full_weight)] = full_weight;
    stub_data[tag(0).field(AuxField::consumed_weight)] = pre_consumed_weight;

    assigned_tags.emplace(1, tag(1));
    stub_data[tag(1).field(MainField::nominal_full_length)] = full_length;

    // The tracker should now pick up the new tools and start tracking
    step_tracker();
    CHECK(tracker.is_tracking(tool(0)));

    {
        const auto report = tracker.filament_report(tool(0));
        REQUIRE(report.has_value());
        CHECK_FALSE(report->full_weight_is_nominal);
        CHECK(report->full_weight_g == full_weight);
        CHECK(report->remaining_weight_g == full_weight - pre_consumed_weight);
    }

    // Cannot track - missing full_legth
    CHECK(!tracker.is_tracking(tool(1)));

    filament_usage_tracker().flush({ .tools = AllTools {} });
    step_tracker();

    // The tracker had no usage to write, so nothing should have been written
    CHECK(write_count == 0);

    // Extrude standard amount
    {
        const float extruded_dist = 50;
        filament_tracker().extruded_distances[tool(0)] = extruded_dist;
        filament_usage_tracker().flush({ .tools = AllTools {} });
        step_tracker();
        REQUIRE(stub_data.contains(tag(0).field(AuxField::consumed_weight)));
        CHECK(stub_data.size() == 4);

        const float consumed_weight = pre_consumed_weight + extruded_dist / full_length * full_weight;
        CHECK(std::any_cast<float>(stub_data[tag(0).field(AuxField::consumed_weight)]) == consumed_weight);

        {
            const auto report = tracker.filament_report(tool(0));
            REQUIRE(report.has_value());
            CHECK(report->remaining_weight_g == full_weight - consumed_weight);
        }
    }

    // Extrude more than what is supposed to be on the spool
    {
        filament_tracker().extruded_distances[tool(0)] = full_length + 100;
        filament_usage_tracker().flush({ .tools = AllTools {} });
        step_tracker();

        const float consumed_weight = pre_consumed_weight + (full_length + 100) / full_length * full_weight;
        CHECK(std::any_cast<float>(stub_data[tag(0).field(AuxField::consumed_weight)]) == consumed_weight);
        CHECK(consumed_weight > full_weight);

        // Should crop to zero

        {
            const auto report = tracker.filament_report(tool(0));
            REQUIRE(report.has_value());
            CHECK(report->remaining_weight_g == 0);
        }
    }
}

TEST_CASE("buddy::openprinttag::filament_usage_tracker::load") {
    auto &tracker = filament_usage_tracker();
    auto &ft = filament_tracker();

    const auto initial_write_count = write_count;

    const VirtualToolIndex t = tool(2);
    const PhysicalToolIndex pt = t.to_physical();
    const ToolTag tg = tag(2);

    const float full_length = 1000;
    const float full_weight = 500;
    const float g_per_mm = full_weight / full_length;
    stub_data[tg.field(MainField::nominal_full_length)] = full_length;
    stub_data[tg.field(MainField::actual_netto_full_weight)] = full_weight;
    stub_data[tg.field(AuxField::consumed_weight)] = 0.0f;

    const auto consumed = [&] {
        return std::any_cast<float>(stub_data[tg.field(AuxField::consumed_weight)]);
    };

    // Tagged spool is linked at the purge, the way Pause marks the filament as loaded
    const auto link_tag = [&] {
        assigned_tags.insert_or_assign(t.to_raw(), tg);
        loaded_filaments.insert_or_assign(t.to_raw(), AdHocFilamentType { t });
    };

    const auto unload = [&] {
        assigned_tags.erase(t.to_raw());
        loaded_filaments.erase(t.to_raw());
        ft.retracted_distances[pt] = std::nullopt;
    };

    // Some filament without a tag was printed; then the tool was emptied
    loaded_filaments.insert_or_assign(t.to_raw(), FilamentType(PresetFilamentType::PLA));
    ft.retracted_distances[pt] = 0;
    ft.extruded_distances[t] = 100;
    step_tracker();
    ft.extruded_distances[t] = 150;
    step_tracker();
    unload();
    step_tracker();

    SECTION("load and purge are charged to the tag") {
        // Feed reaches the nozzle, then continues
        ft.retracted_distances[pt] = 0;
        ft.extruded_distances[t] = 170;
        step_tracker();

        // Purge is planned right after the tag is linked, before the tracker steps
        link_tag();
        ft.extruded_distances[t] = 210;
        step_tracker(); // init
        step_tracker(); // write

        CHECK(tracker.is_tracking(t));
        CHECK(consumed() == 60 * g_per_mm);
        CHECK(tracker.filament_report(t)->remaining_weight_g == full_weight - 60 * g_per_mm);

        // Purge more is charged as well, not twice
        ft.extruded_distances[t] = 220;
        tracker.flush({ .tools = t });
        step_tracker();
        CHECK(consumed() == 70 * g_per_mm);
    }

    SECTION("an aborted load is not charged to the next tag") {
        ft.retracted_distances[pt] = 0;
        ft.extruded_distances[t] = 165;
        step_tracker();

        // Aborted: the filament gets pulled out of the extruder
        ft.retracted_distances[pt] = std::nullopt;
        step_tracker();

        ft.retracted_distances[pt] = 0;
        ft.extruded_distances[t] = 175;
        step_tracker();
        link_tag();
        ft.extruded_distances[t] = 215;
        step_tracker();
        step_tracker();

        CHECK(consumed() == 50 * g_per_mm);
    }

    SECTION("a tag linked to an already loaded filament is charged from the link") {
        loaded_filaments.insert_or_assign(t.to_raw(), FilamentType(PresetFilamentType::PLA));
        ft.retracted_distances[pt] = 0;
        ft.extruded_distances[t] = 300;
        step_tracker();

        link_tag();
        step_tracker();
        ft.extruded_distances[t] = 310;
        tracker.flush({ .tools = t });
        step_tracker();

        CHECK(consumed() == 10 * g_per_mm);
    }

    // Leave the shared stubs as other test cases expect them
    unload();
    step_tracker();
    std::erase_if(stub_data, [&](const auto &item) { return item.first.tag == tg; });
    write_count = initial_write_count;
}
