#include "mission/mission_catalog.hpp"

#include <algorithm>
#include <cctype>
#include <utility>

namespace just_godot {
namespace {

// --- canonical hash helpers (FNV-1a, plan 9.3; same encoding as the runtime,
// consumer and coverage hashes: strings length-prefixed, never truncated) ----

constexpr std::uint64_t kFnvOffsetBasis = 0xcbf29ce484222325ull;
constexpr std::uint64_t kFnvPrime = 0x100000003b3ull;

void mix_byte(std::uint64_t &hash, std::uint8_t byte) noexcept {
    hash ^= byte;
    hash *= kFnvPrime;
}

void mix_u32(std::uint64_t &hash, std::uint32_t value) noexcept {
    for (int shift = 0; shift < 32; shift += 8) {
        mix_byte(hash, static_cast<std::uint8_t>(value >> shift));
    }
}

void mix_u64(std::uint64_t &hash, std::uint64_t value) noexcept {
    for (int shift = 0; shift < 64; shift += 8) {
        mix_byte(hash, static_cast<std::uint8_t>(value >> shift));
    }
}

void mix_text(std::uint64_t &hash, std::string_view text) noexcept {
    mix_u64(hash, static_cast<std::uint64_t>(text.size()));
    for (const char character : text) {
        mix_byte(hash, static_cast<std::uint8_t>(character));
    }
}

std::string lower_ascii(std::string_view text) {
    std::string lowered(text);
    for (char &character : lowered) {
        character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
    }
    return lowered;
}

std::string path_base(std::string_view path) {
    const std::size_t slash = path.find_last_of("\\/");
    return std::string(slash == std::string_view::npos ? path : path.substr(slash + 1));
}

} // namespace

const char *jc_mission_category_name(MissionCategory category) noexcept {
    switch (category) {
    case MissionCategory::mission:
        return "mission";
    case MissionCategory::activity:
        return "activity";
    case MissionCategory::area:
        return "area";
    case MissionCategory::briefing:
        return "briefing";
    case MissionCategory::global:
        return "global";
    }
    return "global";
}

std::span<const ShippedMissionRecord> jc_shipped_missions() noexcept {
    // The single table source (W12.1). Sorted by id; see the header for the
    // evidence. Adding or reordering a row changes list_missions() and the
    // catalog hash - one place, no per-mission engine code.
    static const ShippedMissionRecord kTable[] = {
        {"A1M1", "A1M01", "a1m1_mission.bl", MissionCategory::mission},
        {"A1M1BRIEFING", "A1M1BRIEFING", "a1m1_briefing.bl", MissionCategory::briefing},
        {"A1M2", "A1M02", "a1m2_mission.bl", MissionCategory::mission},
        {"A1M25", "A1M25", "a1m25_mission.bl", MissionCategory::mission},
        {"A1M25BRIEFING", "A1M25BRIEFING", "a1m25_briefing.bl", MissionCategory::briefing},
        {"A1M2BRIEFING", "A1M2BRIEFING", "a1m2_briefing.bl", MissionCategory::briefing},
        {"A1M3", "A1M03", "a1m3_mission.bl", MissionCategory::mission},
        {"A1M3BRIEFING", "A1M3BRIEFING", "a1m3_briefing.bl", MissionCategory::briefing},
        {"A1M4", "A1M04", "a1m4_mission.bl", MissionCategory::mission},
        {"A1M4BRIEFING", "A1M4BRIEFING", "a1m4_briefing.bl", MissionCategory::briefing},
        {"A1M5", "A1M05", "a1m5_mission.bl", MissionCategory::mission},
        {"A1M5BRIEFING", "A1M5BRIEFING", "a1m5_briefing.bl", MissionCategory::briefing},
        {"A2M06", "A2M06", "a2m06_mission.bl", MissionCategory::mission},
        {"A2M06BRIEFING", "A2M06BRIEFING", "a2m06_briefing.bl", MissionCategory::briefing},
        {"A2M07", "A2M07", "a2m07_mission.bl", MissionCategory::mission},
        {"A2M07BRIEFING", "A2M07BRIEFING", "a2m07_briefing.bl", MissionCategory::briefing},
        {"A2M08", "A2M08", "a2m08_mission.bl", MissionCategory::mission},
        {"A2M08BRIEFING", "A2M08BRIEFING", "a2m08_briefing.bl", MissionCategory::briefing},
        {"A2M09", "A2M09", "a2m09_mission.bl", MissionCategory::mission},
        {"A2M09BRIEFING", "A2M09BRIEFING", "a2m09_briefing.bl", MissionCategory::briefing},
        {"A2M10", "A1M10", "a2m10_mission.bl", MissionCategory::mission},
        {"A2M10BRIEFING", "A2M10BRIEFING", "a2m10_briefing.bl", MissionCategory::briefing},
        {"A2M11", "A2M11", "a2m11_mission.bl", MissionCategory::mission},
        {"A2M11BRIEFING", "A2M11BRIEFING", "a2m11_briefing.bl", MissionCategory::briefing},
        {"A2M12", "A2M12", "a2m12_mission.bl", MissionCategory::mission},
        {"A2M12BRIEFING", "A2M12BRIEFING", "a2m12_briefing.bl", MissionCategory::briefing},
        {"A2M13", "A2M13", "a2m13_mission.bl", MissionCategory::mission},
        {"A2M13BRIEFING", "A2M13BRIEFING", "a2m13_briefing.bl", MissionCategory::briefing},
        {"A2M14", "A2M14", "a2m14_mission.bl", MissionCategory::mission},
        {"A2M14BRIEFING", "A2M14BRIEFING", "a2m14_briefing.bl", MissionCategory::briefing},
        {"A2M16", "A2M16", "a2m16_mission.bl", MissionCategory::mission},
        {"A2M16BRIEFING", "A2M16BRIEFING", "a2m16_briefing.bl", MissionCategory::briefing},
        {"A3M15", "A3M15", "a3m15_mission.bl", MissionCategory::mission},
        {"A3M15BRIEFING", "A3M15BRIEFING", "a3m15_briefing.bl", MissionCategory::briefing},
        {"A3M17", "A3M17", "a3m17_mission.bl", MissionCategory::mission},
        {"A3M17BRIEFING", "A3M17BRIEFING", "a3m17_briefing.bl", MissionCategory::briefing},
        {"A3M18", "A3M18", "a3m18_mission.bl", MissionCategory::mission},
        {"A3M18BRIEFING", "A3M18BRIEFING", "a3m18_briefing.bl", MissionCategory::briefing},
        {"A3M19", "A3M19", "a3m19_mission.bl", MissionCategory::mission},
        {"A3M19BRIEFING", "A3M19BRIEFING", "a3m19_briefing.bl", MissionCategory::briefing},
        {"A3M20", "A3M20", "a3m20_mission.bl", MissionCategory::mission},
        {"A3M20BRIEFING", "A3M20BRIEFING", "a3m20_briefing.bl", MissionCategory::briefing},
        {"A3M21BRIEFING", "A3M21BRIEFING", "a3m21_briefing.bl", MissionCategory::briefing},
        {"ANIMATIONS", "ANIMATIONS", "animations.bl", MissionCategory::global},
        {"BENITOLIBEMPLOYER", "BENITOLIBEMPLOYER", "benito_lib_employer.bl", MissionCategory::area},
        {"BENITOSIDEMAIRSTRIKE1", "BENITOSIDEMAIRSTRIKE1", "benito_sidem_airstrike_1.bl",
         MissionCategory::activity},
        {"BENITOSIDEMAIRSTRIKE4", "BENITOSIDEMAIRSTRIKE4", "benito_sidem_airstrike_4.bl",
         MissionCategory::activity},
        {"BENITOSIDEMAIRSTRIKE5", "BENITOSIDEMAIRSTRIKE5", "benito_sidem_airstrike_5.bl",
         MissionCategory::activity},
        {"BENITOSIDEMAIRSTRIKE6", "BENITOSIDEMAIRSTRIKE6", "benito_sidem_airstrike_6.bl",
         MissionCategory::activity},
        {"BENITOSIDEMAIRSTRIKE7", "BENITOSIDEMAIRSTRIKE7", "benito_sidem_airstrike_7.bl",
         MissionCategory::activity},
        {"BENITOSIDEMAIRSTRIKE8", "BENITOSIDEMAIRSTRIKE8", "benito_sidem_airstrike_8.bl",
         MissionCategory::activity},
        {"BENITOSIDEMASSASIN1A", "BENITOSIDEMASSASIN1A", "Benito_SideM_Assasin_1_a.bl",
         MissionCategory::activity},
        {"BENITOSIDEMASSASIN2A", "BENITOSIDEMASSASIN2A", "Benito_SideM_Assasin_2_a.bl",
         MissionCategory::activity},
        {"BENITOSIDEMASSASIN3A", "BENITOSIDEMASSASIN3A", "Benito_SideM_Assasin_3_a.bl",
         MissionCategory::activity},
        {"BENITOSIDEMASSASIN4A", "BENITOSIDEMASSASIN4A", "Benito_SideM_Assasin_4_a.bl",
         MissionCategory::activity},
        {"BENITOSIDEMASSASIN5A", "BENITOSIDEMASSASIN5A", "Benito_SideM_Assasin_5_a.bl",
         MissionCategory::activity},
        {"BENITOSIDEMASSASIN6A", "BENITOSIDEMASSASIN6A", "Benito_SideM_Assasin_6_a.bl",
         MissionCategory::activity},
        {"BENITOSIDEMASSASIN7A", "BENITOSIDEMASSASIN7A", "Benito_SideM_Assasin_7_a.bl",
         MissionCategory::activity},
        {"BENITOSIDEMASSASIN8A", "BENITOSIDEMASSASIN8A", "Benito_SideM_Assasin_8_a.bl",
         MissionCategory::activity},
        {"BENITOSIDEMASSASIN9A", "BENITOSIDEMASSASIN9A", "Benito_SideM_Assasin_9_a.bl",
         MissionCategory::activity},
        {"BENITOSIDEMDESTROY1A", "BENITOSIDEMDESTROY1A", "Benito_SideM_Destroy_1_a.bl",
         MissionCategory::activity},
        {"BENITOSIDEMDESTROY2A", "BENITOSIDEMDESTROY2A", "Benito_SideM_Destroy_2_a.bl",
         MissionCategory::activity},
        {"BENITOSIDEMDESTROY3A", "BENITOSIDEMDESTROY3A", "Benito_SideM_Destroy_3_a.bl",
         MissionCategory::activity},
        {"BENITOSIDEMDESTROY4A", "BENITOSIDEMDESTROY4A", "Benito_SideM_Destroy_4_a.bl",
         MissionCategory::activity},
        {"BENITOSIDEMDESTROY5A", "BENITOSIDEMDESTROY5A", "Benito_SideM_Destroy_5_a.bl",
         MissionCategory::activity},
        {"BENITOSIDEMDESTROY6A", "BENITOSIDEMDESTROY6A", "Benito_SideM_Destroy_6_a.bl",
         MissionCategory::activity},
        {"BENITOSIDEMDESTROY7A", "BENITOSIDEMDESTROY7A", "Benito_SideM_Destroy_7_a.bl",
         MissionCategory::activity},
        {"BENITOSIDEMDESTROY8A", "BENITOSIDEMDESTROY8A", "Benito_SideM_Destroy_8_a.bl",
         MissionCategory::activity},
        {"BENITOSIDEMDESTROY9A", "BENITOSIDEMDESTROY9A", "Benito_SideM_Destroy_9_a.bl",
         MissionCategory::activity},
        {"BENITOSIDEMEXCHANGE10A", "BENITOSIDEMEXCHANGE10A", "Benito_SideM_Exchange_10_a.bl",
         MissionCategory::activity},
        {"BENITOSIDEMEXCHANGE1A", "BENITOSIDEMEXCHANGE1A", "Benito_SideM_Exchange_1_a.bl",
         MissionCategory::activity},
        {"BENITOSIDEMEXCHANGE2A", "BENITOSIDEMEXCHANGE2A", "Benito_SideM_Exchange_2_a.bl",
         MissionCategory::activity},
        {"BENITOSIDEMEXCHANGE3A", "BENITOSIDEMEXCHANGE3A", "Benito_SideM_Exchange_3_a.bl",
         MissionCategory::activity},
        {"BENITOSIDEMEXCHANGE4A", "BENITOSIDEMEXCHANGE4A", "Benito_SideM_Exchange_4_a.bl",
         MissionCategory::activity},
        {"BENITOSIDEMEXCHANGE5A", "BENITOSIDEMEXCHANGE5A", "Benito_SideM_Exchange_5_a.bl",
         MissionCategory::activity},
        {"BENITOSIDEMEXCHANGE6A", "BENITOSIDEMEXCHANGE6A", "Benito_SideM_Exchange_6_a.bl",
         MissionCategory::activity},
        {"BENITOSIDEMEXCHANGE7A", "BENITOSIDEMEXCHANGE7A", "Benito_SideM_Exchange_7_a.bl",
         MissionCategory::activity},
        {"BENITOSIDEMEXCHANGE8A", "BENITOSIDEMEXCHANGE8A", "Benito_SideM_Exchange_8_a.bl",
         MissionCategory::activity},
        {"BENITOSIDEMEXCHANGE9A", "BENITOSIDEMEXCHANGE9A", "Benito_SideM_Exchange_9_a.bl",
         MissionCategory::activity},
        {"BENITOSIDEMHIJACK10A", "BENITOSIDEMHIJACK10A", "Benito_SideM_Hijack_10_a.bl",
         MissionCategory::activity},
        {"BENITOSIDEMHIJACK1A", "BENITOSIDEMHIJACK1A", "Benito_SideM_Hijack_1_a.bl",
         MissionCategory::activity},
        {"BENITOSIDEMHIJACK2A", "BENITOSIDEMHIJACK2A", "Benito_SideM_Hijack_2_a.bl",
         MissionCategory::activity},
        {"BENITOSIDEMHIJACK3A", "BENITOSIDEMHIJACK3A", "Benito_SideM_Hijack_3_a.bl",
         MissionCategory::activity},
        {"BENITOSIDEMHIJACK4A", "BENITOSIDEMHIJACK4A", "Benito_SideM_Hijack_4_a.bl",
         MissionCategory::activity},
        {"BENITOSIDEMHIJACK5A", "BENITOSIDEMHIJACK5A", "Benito_SideM_Hijack_5_a.bl",
         MissionCategory::activity},
        {"BENITOSIDEMHIJACK6A", "BENITOSIDEMHIJACK6A", "Benito_SideM_Hijack_6_a.bl",
         MissionCategory::activity},
        {"BENITOSIDEMHIJACK7A", "BENITOSIDEMHIJACK7A", "Benito_SideM_Hijack_7_a.bl",
         MissionCategory::activity},
        {"BENITOSIDEMHIJACK8A", "BENITOSIDEMHIJACK8A", "Benito_SideM_Hijack_8_a.bl",
         MissionCategory::activity},
        {"BENITOSIDEMHIJACK9A", "BENITOSIDEMHIJACK9A", "Benito_SideM_Hijack_9_a.bl",
         MissionCategory::activity},
        {"BENITOSIDEMSTEAL1A", "BENITOSIDEMSTEAL1A", "Benito_SideM_Steal_1_a.bl",
         MissionCategory::activity},
        {"BENITOSIDEMSTEAL2A", "BENITOSIDEMSTEAL2A", "Benito_SideM_Steal_2_a.bl",
         MissionCategory::activity},
        {"BENITOSIDEMSTEAL3A", "BENITOSIDEMSTEAL3A", "Benito_SideM_Steal_3_a.bl",
         MissionCategory::activity},
        {"BENITOSIDEMSTEAL5A", "BENITOSIDEMSTEAL5A", "Benito_SideM_Steal_5_a.bl",
         MissionCategory::activity},
        {"BENITOSIDEMSTEAL6A", "BENITOSIDEMSTEAL6A", "Benito_SideM_Steal_6_a.bl",
         MissionCategory::activity},
        {"BENITOSIDEMSTEAL8A", "BENITOSIDEMSTEAL8A", "Benito_SideM_Steal_8_a.bl",
         MissionCategory::activity},
        {"BENITOSIDEMSTEAL9A", "BENITOSIDEMSTEAL9A", "Benito_SideM_Steal_9_a.bl",
         MissionCategory::activity},
        {"BENITOSMEMPLOYER", "BENITOSMEMPLOYER", "benito_sm_employer.bl", MissionCategory::area},
        {"BOOKMARKS", "BOOKMARKS", "bookmarks.bl", MissionCategory::global},
        {"COLLECTMISSIONS", "COLLECTMISSIONS", "collectmissions.bl", MissionCategory::global},
        {"DEALERS", "DEALERS", "dealers.bl", MissionCategory::global},
        {"EXTRACTION", "EXTRACTION", "extraction.bl", MissionCategory::global},
        {"FRONTENDPC", "FRONTENDPC", "frontend_pc.bl", MissionCategory::global},
        {"GAMEOVERTEXTS", "GAMEOVERTEXTS", "gameovertexts.bl", MissionCategory::global},
        {"GUIPC", "GUIPC", "gui_pc.bl", MissionCategory::global},
        {"ICONS", "ICONS", "icons.bl", MissionCategory::global},
        {"JIMENEZSIDEMDESTROY10A", "JIMENEZSIDEMDESTROY10A", "Jimenez_SideM_Destroy_10_a.bl",
         MissionCategory::activity},
        {"JIMENEZSIDEMDESTROY1A", "JIMENEZSIDEMDESTROY1A", "Jimenez_SideM_Destroy_1_a.bl",
         MissionCategory::activity},
        {"JIMENEZSIDEMDESTROY2A", "JIMENEZSIDEMDESTROY2A", "Jimenez_SideM_Destroy_2_a.bl",
         MissionCategory::activity},
        {"JIMENEZSIDEMDESTROY3A", "JIMENEZSIDEMDESTROY3A", "Jimenez_SideM_Destroy_3_a.bl",
         MissionCategory::activity},
        {"JIMENEZSIDEMDESTROY4A", "JIMENEZSIDEMDESTROY4A", "Jimenez_SideM_Destroy_4_a.bl",
         MissionCategory::activity},
        {"JIMENEZSIDEMDESTROY5A", "JIMENEZSIDEMDESTROY5A", "Jimenez_SideM_Destroy_5_a.bl",
         MissionCategory::activity},
        {"JIMENEZSIDEMDESTROY6A", "JIMENEZSIDEMDESTROY6A", "Jimenez_SideM_Destroy_6_a.bl",
         MissionCategory::activity},
        {"JIMENEZSIDEMDESTROY7A", "JIMENEZSIDEMDESTROY7A", "Jimenez_SideM_Destroy_7_a.bl",
         MissionCategory::activity},
        {"JIMENEZSIDEMDESTROY8A", "JIMENEZSIDEMDESTROY8A", "Jimenez_SideM_Destroy_8_a.bl",
         MissionCategory::activity},
        {"JIMENEZSIDEMDESTROY9A", "JIMENEZSIDEMDESTROY9A", "Jimenez_SideM_Destroy_9_a.bl",
         MissionCategory::activity},
        {"JIMENEZSMDROPOFF", "JIMENEZSMDROPOFF", "jimenez_sm_dropoff.bl", MissionCategory::area},
        {"LIBSETPICKS1", "LIBSETPICKS1", "libsetpicks1.bl", MissionCategory::global},
        {"MISSIONS", "MISSIONS", "missions.bl", MissionCategory::global},
        {"MUSIC", "MUSIC", "music.bl", MissionCategory::global},
        {"ORTEGASMDROPOFF", "ORTEGASMDROPOFF", "ortega_sm_dropoff.bl", MissionCategory::area},
        {"PALETTE", "PALETTE", "palette.bl", MissionCategory::global},
        {"PARTICLES", "PARTICLES", "particles.bl", MissionCategory::global},
        {"PCTEXT", "PCTEXT", "pc_text.bl", MissionCategory::global},
        {"PROVINCECAPITALS", "PROVINCECAPITALS", "province_capitals.bl", MissionCategory::global},
        {"PROVINCETEXTS", "PROVINCETEXTS", "provincetexts.bl", MissionCategory::global},
        {"RACEMISSIONS", "RACEMISSIONS", "racemissions.bl", MissionCategory::global},
        {"RANKS", "RANKS", "ranks.bl", MissionCategory::global},
        {"RMTR01", "RMTR01", "rm_tr_01.bl", MissionCategory::activity},
        {"RMTR09", "RMTR09", "rm_tr_09.bl", MissionCategory::activity},
        {"RMTR10", "RMTR10", "rm_tr_10.bl", MissionCategory::activity},
        {"RMTR11", "RMTR11", "rm_tr_11.bl", MissionCategory::activity},
        {"RMTR12", "RMTR12", "rm_tr_12.bl", MissionCategory::activity},
        {"RMTR13", "RMTR13", "rm_tr_13.bl", MissionCategory::activity},
        {"RMTR14", "RMTR14", "rm_tr_14.bl", MissionCategory::activity},
        {"RMTR15", "RMTR15", "rm_tr_15.bl", MissionCategory::activity},
        {"RMTR16", "RMTR16", "rm_tr_16.bl", MissionCategory::activity},
        {"ROBERTOLIBEMPLOYER", "ROBERTOLIBEMPLOYER", "roberto_lib_employer.bl",
         MissionCategory::area},
        {"ROBERTOSIDEMAIRSTRIKE1", "ROBERTOSIDEMAIRSTRIKE1", "roberto_sidem_airstrike_1.bl",
         MissionCategory::activity},
        {"ROBERTOSIDEMAIRSTRIKE2", "ROBERTOSIDEMAIRSTRIKE2", "roberto_sidem_airstrike_2.bl",
         MissionCategory::activity},
        {"ROBERTOSIDEMAIRSTRIKE3", "ROBERTOSIDEMAIRSTRIKE3", "roberto_sidem_airstrike_3.bl",
         MissionCategory::activity},
        {"ROBERTOSIDEMAIRSTRIKE4", "ROBERTOSIDEMAIRSTRIKE4", "roberto_sidem_airstrike_4.bl",
         MissionCategory::activity},
        {"ROBERTOSIDEMAIRSTRIKE5", "ROBERTOSIDEMAIRSTRIKE5", "roberto_sidem_airstrike_5.bl",
         MissionCategory::activity},
        {"ROBERTOSIDEMAIRSTRIKE6", "ROBERTOSIDEMAIRSTRIKE6", "roberto_sidem_airstrike_6.bl",
         MissionCategory::activity},
        {"ROBERTOSIDEMAIRSTRIKE9", "ROBERTOSIDEMAIRSTRIKE9", "roberto_sidem_airstrike_9.bl",
         MissionCategory::activity},
        {"ROBERTOSIDEMASSASIN1A", "ROBERTOSIDEMASSASIN1A", "Roberto_SideM_Assasin_1_a.bl",
         MissionCategory::activity},
        {"ROBERTOSIDEMASSASIN2A", "ROBERTOSIDEMASSASIN2A", "Roberto_SideM_Assasin_2_a.bl",
         MissionCategory::activity},
        {"ROBERTOSIDEMASSASIN3A", "ROBERTOSIDEMASSASIN3A", "Roberto_SideM_Assasin_3_a.bl",
         MissionCategory::activity},
        {"ROBERTOSIDEMASSASIN4A", "ROBERTOSIDEMASSASIN4A", "Roberto_SideM_Assasin_4_a.bl",
         MissionCategory::activity},
        {"ROBERTOSIDEMASSASIN5A", "ROBERTOSIDEMASSASIN5A", "Roberto_SideM_Assasin_5_a.bl",
         MissionCategory::activity},
        {"ROBERTOSIDEMASSASIN6A", "ROBERTOSIDEMASSASIN6A", "Roberto_SideM_Assasin_6_a.bl",
         MissionCategory::activity},
        {"ROBERTOSIDEMASSASIN7A", "ROBERTOSIDEMASSASIN7A", "Roberto_SideM_Assasin_7_a.bl",
         MissionCategory::activity},
        {"ROBERTOSIDEMASSASIN8A", "ROBERTOSIDEMASSASIN8A", "Roberto_SideM_Assasin_8_a.bl",
         MissionCategory::activity},
        {"ROBERTOSIDEMASSASIN9A", "ROBERTOSIDEMASSASIN9A", "Roberto_SideM_Assasin_9_a.bl",
         MissionCategory::activity},
        {"ROBERTOSIDEMEXCHANGE10A", "ROBERTOSIDEMEXCHANGE10A", "Roberto_SideM_Exchange_10_a.bl",
         MissionCategory::activity},
        {"ROBERTOSIDEMEXCHANGE1A", "ROBERTOSIDEMEXCHANGE1A", "Roberto_SideM_Exchange_1_a.bl",
         MissionCategory::activity},
        {"ROBERTOSIDEMEXCHANGE2A", "ROBERTOSIDEMEXCHANGE2A", "Roberto_SideM_Exchange_2_a.bl",
         MissionCategory::activity},
        {"ROBERTOSIDEMEXCHANGE3A", "ROBERTOSIDEMEXCHANGE3A", "Roberto_SideM_Exchange_3_a.bl",
         MissionCategory::activity},
        {"ROBERTOSIDEMEXCHANGE4A", "ROBERTOSIDEMEXCHANGE4A", "Roberto_SideM_Exchange_4_a.bl",
         MissionCategory::activity},
        {"ROBERTOSIDEMEXCHANGE5A", "ROBERTOSIDEMEXCHANGE5A", "Roberto_SideM_Exchange_5_a.bl",
         MissionCategory::activity},
        {"ROBERTOSIDEMEXCHANGE6A", "ROBERTOSIDEMEXCHANGE6A", "Roberto_SideM_Exchange_6_a.bl",
         MissionCategory::activity},
        {"ROBERTOSIDEMEXCHANGE7A", "ROBERTOSIDEMEXCHANGE7A", "Roberto_SideM_Exchange_7_a.bl",
         MissionCategory::activity},
        {"ROBERTOSIDEMEXCHANGE8A", "ROBERTOSIDEMEXCHANGE8A", "Roberto_SideM_Exchange_8_a.bl",
         MissionCategory::activity},
        {"ROBERTOSIDEMEXCHANGE9A", "ROBERTOSIDEMEXCHANGE9A", "Roberto_SideM_Exchange_9_a.bl",
         MissionCategory::activity},
        {"ROBERTOSIDEMHIJACK1A", "ROBERTOSIDEMHIJACK1A", "Roberto_SideM_Hijack_1_a.bl",
         MissionCategory::activity},
        {"ROBERTOSIDEMHIJACK2A", "ROBERTOSIDEMHIJACK2A", "Roberto_SideM_Hijack_2_a.bl",
         MissionCategory::activity},
        {"ROBERTOSIDEMHIJACK3A", "ROBERTOSIDEMHIJACK3A", "Roberto_SideM_Hijack_3_a.bl",
         MissionCategory::activity},
        {"ROBERTOSIDEMHIJACK4A", "ROBERTOSIDEMHIJACK4A", "Roberto_SideM_Hijack_4_a.bl",
         MissionCategory::activity},
        {"ROBERTOSIDEMHIJACK6A", "ROBERTOSIDEMHIJACK6A", "Roberto_SideM_Hijack_6_a.bl",
         MissionCategory::activity},
        {"ROBERTOSIDEMSTEAL10A", "ROBERTOSIDEMSTEAL10A", "Roberto_Sidem_Steal_10_a.bl",
         MissionCategory::activity},
        {"ROBERTOSIDEMSTEAL1A", "ROBERTOSIDEMSTEAL1A", "Roberto_SideM_Steal_1_a.bl",
         MissionCategory::activity},
        {"ROBERTOSIDEMSTEAL2A", "ROBERTOSIDEMSTEAL2A", "Roberto_SideM_Steal_2_a.bl",
         MissionCategory::activity},
        {"ROBERTOSIDEMSTEAL3A", "ROBERTOSIDEMSTEAL3A", "Roberto_SideM_Steal_3_a.bl",
         MissionCategory::activity},
        {"ROBERTOSIDEMSTEAL4A", "ROBERTOSIDEMSTEAL4A", "Roberto_SideM_Steal_4_a.bl",
         MissionCategory::activity},
        {"ROBERTOSIDEMSTEAL5A", "ROBERTOSIDEMSTEAL5A", "Roberto_SideM_Steal_5_a.bl",
         MissionCategory::activity},
        {"ROBERTOSIDEMSTEAL6A", "ROBERTOSIDEMSTEAL6A", "Roberto_SideM_Steal_6_a.bl",
         MissionCategory::activity},
        {"ROBERTOSIDEMSTEAL7A", "ROBERTOSIDEMSTEAL7A", "Roberto_SideM_Steal_7_a.bl",
         MissionCategory::activity},
        {"ROBERTOSIDEMSTEAL9A", "ROBERTOSIDEMSTEAL9A", "Roberto_SideM_Steal_9_a.bl",
         MissionCategory::activity},
        {"ROBERTOSMEMPLOYER", "ROBERTOSMEMPLOYER", "roberto_sm_employer.bl", MissionCategory::area},
        {"SAFEHOUSES", "SAFEHOUSES", "safehouses.bl", MissionCategory::global},
        {"SETTINGS", "SETTINGS", "settings.bl", MissionCategory::global},
        {"SETTLEMENTSICONS", "SETTLEMENTSICONS", "settlements_icons.bl", MissionCategory::global},
        {"SIDEMISSIONDROPOFF", "SIDEMISSIONDROPOFF", "sidemission_dropoff.bl",
         MissionCategory::activity},
        {"SIDEMISSIONHIJACKDROPOFFLOGIC", "SIDEMISSIONHIJACKDROPOFFLOGIC",
         "sidemission_hijack_dropoff_logic.bl", MissionCategory::activity},
        {"SIDEMISSIONS", "SIDEMISSIONS", "sidemissions.bl", MissionCategory::activity},
        {"TOMASSIDEMSEIZE10A", "TOMASSIDEMSEIZE10A", "Tomas_SideM_Seize_10_a.bl",
         MissionCategory::activity},
        {"TOMASSIDEMSEIZE1A", "TOMASSIDEMSEIZE1A", "Tomas_SideM_Seize_1_a.bl",
         MissionCategory::activity},
        {"TOMASSIDEMSEIZE2A", "TOMASSIDEMSEIZE2A", "Tomas_SideM_Seize_2_a.bl",
         MissionCategory::activity},
        {"TOMASSIDEMSEIZE3A", "TOMASSIDEMSEIZE3A", "Tomas_SideM_Seize_3_a.bl",
         MissionCategory::activity},
        {"TOMASSIDEMSEIZE4A", "TOMASSIDEMSEIZE4A", "Tomas_SideM_Seize_4_a.bl",
         MissionCategory::activity},
        {"TOMASSIDEMSEIZE5A", "TOMASSIDEMSEIZE5A", "Tomas_SideM_Seize_5_a.bl",
         MissionCategory::activity},
        {"TOMASSIDEMSEIZE6A", "TOMASSIDEMSEIZE6A", "Tomas_SideM_Seize_6_a.bl",
         MissionCategory::activity},
        {"TOMASSIDEMSEIZE7A", "TOMASSIDEMSEIZE7A", "Tomas_SideM_Seize_7_a.bl",
         MissionCategory::activity},
        {"TOMASSIDEMSEIZE8A", "TOMASSIDEMSEIZE8A", "Tomas_SideM_Seize_8_a.bl",
         MissionCategory::activity},
        {"TOMASSIDEMSEIZE9A", "TOMASSIDEMSEIZE9A", "Tomas_SideM_Seize_9_a.bl",
         MissionCategory::activity},
        {"TUTORIALS", "TUTORIALS", "tutorials.bl", MissionCategory::global},
        {"VEHICLEBOOKMARKS", "VEHICLEBOOKMARKS", "vehicle_bookmarks.bl", MissionCategory::global},
        {"WORLDSIMDEBUG", "WORLDSIMDEBUG", "worldsim_debug.bl", MissionCategory::global},
        {"WORLDSIMDIALOGUE", "WORLDSIMDIALOGUE", "world_sim_dialogue.bl", MissionCategory::global},
        {"WORLDSIMULATION", "WORLDSIMULATION", "worldsimulation.bl", MissionCategory::global},
        {"WSM", "WSM", "wsm.bl", MissionCategory::global},
        {"WSMDEBUG", "WSMDEBUG", "wsm_debug.bl", MissionCategory::global},
    };
    return kTable;
}

JCResult<std::size_t> MissionCatalog::add(std::string id, MissionDefinition definition) {
    if (id.empty()) {
        return JCResult<std::size_t>::err(JCError{JCErrorCode::invalid_argument, "mission_catalog",
                                                  0, "mission id must not be empty"});
    }
    if (index_by_id_.contains(id)) {
        return JCResult<std::size_t>::err(JCError{JCErrorCode::invalid_argument, "mission_catalog",
                                                  0, "duplicate mission id: " + id});
    }
    const std::size_t index = entries_.size();
    MissionCatalogEntry entry;
    entry.id = std::move(id);
    entry.definition = std::move(definition);
    entries_.push_back(std::move(entry));
    index_by_id_.emplace(entries_.back().id, index);
    return JCResult<std::size_t>::ok(index);
}

JCResult<std::size_t> MissionCatalog::add_shipped(const ShippedMissionRecord &record) {
    if (record.id.empty()) {
        return JCResult<std::size_t>::err(JCError{JCErrorCode::invalid_argument, "mission_catalog",
                                                  0, "mission id must not be empty"});
    }
    if (record.archive_name.empty()) {
        return JCResult<std::size_t>::err(
            JCError{JCErrorCode::invalid_argument, "mission_catalog", 0,
                    "shipped mission '" + record.id + "' has no archive name"});
    }
    if (index_by_id_.contains(record.id)) {
        return JCResult<std::size_t>::err(JCError{JCErrorCode::invalid_argument, "mission_catalog",
                                                  0, "duplicate mission id: " + record.id});
    }
    MissionCatalogEntry entry;
    entry.id = record.id;
    entry.display_name = record.display_name;
    entry.archive_name = record.archive_name;
    entry.category = record.category;
    entry.shipped = true;
    const std::size_t index = entries_.size();
    entries_.push_back(std::move(entry));
    index_by_id_.emplace(entries_.back().id, index);
    return JCResult<std::size_t>::ok(index);
}

MissionCatalog MissionCatalog::shipped() {
    MissionCatalog catalog;
    for (const ShippedMissionRecord &record : jc_shipped_missions()) {
        // The table is unique by construction (a test pins it); a duplicate
        // would keep the first row and drop the later one rather than crash.
        (void)catalog.add_shipped(record);
    }
    return catalog;
}

const MissionCatalogEntry *MissionCatalog::find(std::string_view id) const noexcept {
    const auto found = index_by_id_.find(std::string(id));
    if (found == index_by_id_.end()) {
        return nullptr;
    }
    return &entries_[found->second];
}

JCResult<const MissionCatalogEntry *> MissionCatalog::resolve(std::string_view id) const {
    if (const MissionCatalogEntry *entry = find(id); entry != nullptr) {
        return JCResult<const MissionCatalogEntry *>::ok(entry);
    }
    return JCResult<const MissionCatalogEntry *>::err(
        JCError{JCErrorCode::out_of_range, "mission_catalog", 0,
                "mission not found in catalog: " + std::string(id)});
}

JCResult<std::vector<std::uint8_t>>
MissionCatalog::resolve_mission(std::string_view id, const ArchiveReader &archive) const {
    const MissionCatalogEntry *entry = find(id);
    if (entry == nullptr) {
        return JCResult<std::vector<std::uint8_t>>::err(
            JCError{JCErrorCode::out_of_range, "mission_catalog", 0,
                    "mission not found in catalog: " + std::string(id)});
    }
    if (entry->archive_name.empty()) {
        return JCResult<std::vector<std::uint8_t>>::err(
            JCError{JCErrorCode::invalid_argument, "mission_catalog", 0,
                    "mission '" + entry->id + "' has no archive name"});
    }
    const std::vector<SarcMatch> matches = archive.find_entries(entry->archive_name);
    if (matches.empty()) {
        return JCResult<std::vector<std::uint8_t>>::err(
            JCError{JCErrorCode::out_of_range, "mission_catalog", 0,
                    "unresolved mission '" + entry->id + "' (" + entry->archive_name +
                        "): no archive entry"});
    }
    JCResult<std::vector<std::uint8_t>> payload =
        archive.read_entry_bounded(matches.front().record, matches.front().name);
    if (!payload.has_value()) {
        // Forward the archive's code/source/offset, adding the mission id.
        return JCResult<std::vector<std::uint8_t>>::err(
            JCError{payload.error().code, payload.error().source, payload.error().offset,
                    "mission '" + entry->id + "' (" + entry->archive_name +
                        "): " + payload.error().reason});
    }
    return payload;
}

MissionCatalogCensus MissionCatalog::census(const ArchiveReader &archive) const {
    MissionCatalogCensus result;
    result.total = entries_.size();

    // One SARC table pass over the archive (basename lowercase -> first match,
    // the same first-match rule find_entries uses in record/entry order).
    std::map<std::string, SarcMatch> by_base;
    std::size_t record_index = 0;
    for (const PcTabRecord &record : archive.table().records()) {
        const JCResult<std::vector<SarcEntry>> entries = archive.list_sarc(record);
        if (entries.has_value()) {
            std::size_t entry_index = 0;
            for (const SarcEntry &entry : entries.value()) {
                const std::string base = lower_ascii(path_base(entry.name));
                if (!by_base.contains(base)) {
                    SarcMatch match;
                    match.record_index = record_index;
                    match.record = record;
                    match.entry_index = entry_index;
                    match.name = entry.name;
                    match.offset = entry.offset;
                    match.size = entry.size;
                    by_base.emplace(base, std::move(match));
                }
                ++entry_index;
            }
        }
        ++record_index;
    }

    for (const MissionCatalogEntry &entry : entries_) {
        if (entry.archive_name.empty()) {
            result.misses.push_back(
                MissionCatalogMiss{entry.id, entry.archive_name, "no archive name registered"});
            continue;
        }
        const auto found = by_base.find(lower_ascii(path_base(entry.archive_name)));
        if (found == by_base.end()) {
            result.misses.push_back(
                MissionCatalogMiss{entry.id, entry.archive_name,
                                   "no archive entry named '" + entry.archive_name + "'"});
            continue;
        }
        const JCResult<std::vector<std::uint8_t>> payload =
            archive.read_entry_bounded(found->second.record, found->second.name);
        if (!payload.has_value()) {
            result.misses.push_back(MissionCatalogMiss{
                entry.id, entry.archive_name, "archive read failed: " + payload.error().format()});
            continue;
        }
        ++result.resolved;
        result.resolved_bytes += payload.value().size();
    }
    result.unresolved = result.total - result.resolved;

    std::uint64_t hash = kFnvOffsetBasis;
    mix_u64(hash, result.total);
    mix_u64(hash, result.resolved);
    mix_u64(hash, result.unresolved);
    mix_u64(hash, result.resolved_bytes);
    mix_u64(hash, result.misses.size());
    for (const MissionCatalogMiss &miss : result.misses) {
        mix_text(hash, miss.id);
        mix_text(hash, miss.archive_name);
        mix_text(hash, miss.reason);
    }
    result.canonical_hash = hash;
    return result;
}

std::vector<std::string> MissionCatalog::ids() const {
    std::vector<std::string> result;
    result.reserve(entries_.size());
    for (const MissionCatalogEntry &entry : entries_) {
        result.push_back(entry.id);
    }
    return result;
}

std::uint64_t MissionCatalog::canonical_hash() const noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    mix_u64(hash, entries_.size());
    for (const MissionCatalogEntry &entry : entries_) {
        mix_text(hash, entry.id);
        const MissionDefinition &definition = entry.definition;
        mix_text(hash, definition.source);
        mix_u32(hash, static_cast<std::uint32_t>(definition.provenance));
        mix_u64(hash, definition.roots.size());
        mix_u64(hash, definition.objects.size());
        for (const MissionClassCount &row : definition.class_census) {
            mix_text(hash, row.class_name);
            mix_u64(hash, row.count);
        }
        for (const MissionObject &object : definition.objects) {
            mix_u64(hash, object.root_index);
            mix_text(hash, object.class_name.value_or(std::string()));
            mix_text(hash, object.display.value_or(std::string()));
        }
        // W12.1 shipped metadata (empty/default for add()-registered entries).
        mix_text(hash, entry.display_name);
        mix_text(hash, entry.archive_name);
        mix_u32(hash, static_cast<std::uint32_t>(entry.category));
        mix_byte(hash, entry.shipped ? 1U : 0U);
    }
    return hash;
}

} // namespace just_godot
