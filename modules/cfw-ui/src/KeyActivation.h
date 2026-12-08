#pragma once

// When a key activates a focused control as a click would (internal).

#include "cfw/core/Input.h"
#include "cfw/ui/Element.h"
#include "cfw/ui/Surface.h"

namespace cfw::detail {

// Enter always; Space only when the control was reached with the keyboard
// (its focus is shown). After a pointer click, the control keeps the focus
// but Space goes on to the window's shortcuts (a player's play / pause)
// instead of pressing it again.
inline bool activatesControl(const Element &control, const KeyEvent &event) {
    if (event.type != KeyEvent::Type::Press || event.repeat) {
        return false;
    }
    if (event.key == Key::Enter) {
        return true;
    }
    const Surface *surface = control.surface();
    return event.key == Key::Space && (!surface || surface->focusVisible());
}

} // namespace cfw::detail
