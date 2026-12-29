// am-ui only (#353): set AppUserModelID before main() for taskbar grouping.
// Linked as an object file so the unused static initializer isn't dropped.

#include "app_user_model_id.hpp"

namespace {

struct SetAppUserModelId {
    SetAppUserModelId() {
        static_cast<void>(am::pal::set_process_app_user_model_id());
    }
};

const SetAppUserModelId set_app_user_model_id;

} // namespace
