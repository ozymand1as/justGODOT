#include "extension/jc_extension.hpp"

#include "core/provenance.hpp"

#include <string>

namespace godot {

namespace {

String compiler_label() {
#if defined(__clang__)
    return String("clang ") + String(__clang_version__);
#elif defined(__GNUC__)
    return String("gcc ") + String::num_int64(__GNUC__) + "." + String::num_int64(__GNUC_MINOR__);
#elif defined(_MSC_VER)
    return String("msvc ") + String::num_int64(_MSC_FULL_VER);
#else
    return "unknown";
#endif
}

} // namespace

void JCProbe::_bind_methods() {
    ClassDB::bind_method(D_METHOD("get_build_info"), &JCProbe::get_build_info);
}

Dictionary JCProbe::get_build_info() const {
    Dictionary info;
    info["name"] = "just_godot";
    info["version"] = JC_EXTENSION_VERSION;
    info["godot_cpp_commit"] = JC_GODOT_CPP_COMMIT;
    info["cxx_standard"] = "C++20";
    info["build_type"] = JC_BUILD_TYPE;
    info["compiler"] = compiler_label();

    Array labels;
    for (const auto provenance :
         {just_godot::JCProvenance::decoded, just_godot::JCProvenance::oracle_measured,
          just_godot::JCProvenance::native, just_godot::JCProvenance::fallback,
          just_godot::JCProvenance::unknown}) {
        const std::string_view name = just_godot::jc_provenance_name(provenance);
        labels.push_back(String(std::string(name).c_str()));
    }
    info["provenance_labels"] = labels;
    return info;
}

} // namespace godot
