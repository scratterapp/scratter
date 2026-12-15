// am-ui only (issue #353): gives the process its AppUserModelID before main(),
// so the window groups with the Start Menu shortcut that has the same ID. See
// app_user_model_id.hpp. The daemon sets its own when it opens the media
// controls.
//
// A static object's constructor runs before main(). The program never names
// it, so CMake links this file's object straight in rather than from a static
// library, where the linker would leave out an object nothing refers to.

#include "app_user_model_id.hpp"

namespace {

struct SetAppUserModelId {
    SetAppUserModelId() {
        // Nothing to do if it fails: the window just groups by path, as before.
        static_cast<void>(am::pal::set_process_app_user_model_id());
    }
};

const SetAppUserModelId set_app_user_model_id;

} // namespace
