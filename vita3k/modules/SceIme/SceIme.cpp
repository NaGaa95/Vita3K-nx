// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License along
// with this program; if not, write to the Free Software Foundation, Inc.,
// 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.

#include <module/module.h>

#include <ime/functions.h>
#include <ime/types.h>
#include <kernel/state.h>

#include <algorithm>
#include <mutex>

#include <util/lock_and_find.h>

#if defined(__ANDROID__) || defined(__SWITCH__)
#include <ime/keyboard.h>
#endif

#include <util/tracy.h>
TRACY_MODULE_NAME(SceIme);

EXPORT(void, SceImeEventHandler, Ptr<void> arg, const SceImeEvent *e) {
    TRACY_FUNC(SceImeEventHandler, arg, e);
    Ptr<SceImeEvent> e1 = Ptr<SceImeEvent>(alloc(emuenv.mem, sizeof(SceImeEvent), "ime2"));
    memcpy(e1.get(emuenv.mem), e, sizeof(SceImeEvent));
    auto thread = emuenv.kernel.get_thread(thread_id);
    thread->call_guest(emuenv.ime.param.handler.address(), { arg.address(), e1.address() });
    free(emuenv.mem, e1.address());
}

EXPORT(SceInt32, sceImeClose) {
    TRACY_FUNC(sceImeClose);
    emuenv.ime.state = false;
    emuenv.ime.event_id = SCE_IME_EVENT_OPEN;
    emuenv.ime.queued_event_id = SCE_IME_EVENT_OPEN;

    if (emuenv.ime.param.inputTextBuffer.address())
        free(emuenv.mem, emuenv.ime.param.inputTextBuffer.address());
    emuenv.ime.param.inputTextBuffer = Ptr<SceWChar16>();

#if defined(__ANDROID__) || defined(__SWITCH__)
    ime::set_keyboard_active(false);
#endif

    return 0;
}

EXPORT(SceInt32, sceImeOpen, SceImeParam *param) {
    TRACY_FUNC(sceImeOpen, param);
    emuenv.ime.caps_level = 0;
    emuenv.ime.caretIndex = 0;
    emuenv.ime.edit_text = {};
    emuenv.ime.enter_label.clear();
    emuenv.ime.str.clear();
    emuenv.ime.param = *param;

    switch (emuenv.ime.param.enterLabel) {
    case SCE_IME_ENTER_LABEL_DEFAULT:
        emuenv.ime.enter_label = "Enter";
        break;
    case SCE_IME_ENTER_LABEL_SEND:
        emuenv.ime.enter_label = "Send";
        break;
    case SCE_IME_ENTER_LABEL_SEARCH:
        emuenv.ime.enter_label = "Search";
        break;
    case SCE_IME_ENTER_LABEL_GO:
        emuenv.ime.enter_label = "Go";
        break;
    default: break;
    }

    emuenv.ime.edit_text.str = emuenv.ime.param.inputTextBuffer;
    // In UTF-16 characters, not bytes: half the size overflowed the guest heap.
    emuenv.ime.param.inputTextBuffer = Ptr<SceWChar16>(alloc(emuenv.mem, (SCE_IME_MAX_PREEDIT_LENGTH + emuenv.ime.param.maxTextLength + 1) * sizeof(SceWChar16), "ime_str"));
    emuenv.ime.str = emuenv.ime.param.initialText ? reinterpret_cast<char16_t *>(emuenv.ime.param.initialText.get(emuenv.mem)) : u"";
    if (!emuenv.ime.str.empty())
        emuenv.ime.caretIndex = emuenv.ime.edit_text.caretIndex = emuenv.ime.edit_text.preeditIndex = static_cast<SceUInt32>(emuenv.ime.str.length());
    else
        emuenv.ime.caps_level = 1;

    emuenv.ime.event_id = SCE_IME_EVENT_OPEN;
    emuenv.ime.queued_event_id = SCE_IME_EVENT_OPEN;
    emuenv.ime.open_event_pending = true;
    emuenv.ime.state = true;

#if defined(__ANDROID__) || defined(__SWITCH__)
    ime::set_keyboard_active(true);
#endif

    SceImeEvent e{};
    memset(&e, 0, sizeof(e));

    return 0;
}

// The setters store what they are given and queue the event; sceImeUpdate
// delivers it, with only that event's member of the union filled. Calling the
// game's handler from inside a setter (with an event id never set) and writing
// the caret over the text are gone.
EXPORT(SceInt32, sceImeSetCaret, const SceImeCaret *caret) {
    TRACY_FUNC(sceImeSetCaret, caret);
    if (!caret)
        return RET_ERROR(SCE_IME_ERROR_INVALID_POINTER);
    if (!emuenv.ime.state)
        return RET_ERROR(SCE_IME_ERROR_NOT_OPENED);

    std::lock_guard lock(emuenv.ime.mutex);
    emuenv.ime.caretIndex = caret->index;
    emuenv.ime.edit_text.caretIndex = caret->index;
    emuenv.ime.queue_event(SCE_IME_EVENT_UPDATE_CARET);

    return 0;
}

EXPORT(SceInt32, sceImeSetPreeditGeometry, const SceImePreeditGeometry *preedit) {
    TRACY_FUNC(sceImeSetPreeditGeometry, preedit);
    if (!preedit)
        return RET_ERROR(SCE_IME_ERROR_INVALID_POINTER);
    if (!emuenv.ime.state)
        return RET_ERROR(SCE_IME_ERROR_NOT_OPENED);

    std::lock_guard lock(emuenv.ime.mutex);
    emuenv.ime.preedit_rect.x = preedit->x;
    emuenv.ime.preedit_rect.y = preedit->y;
    emuenv.ime.preedit_rect.height = preedit->height;
    emuenv.ime.queue_event(SCE_IME_EVENT_CHANGE_SIZE);

    return 0;
}

EXPORT(SceInt32, sceImeSetText, const SceWChar16 *text, SceUInt32 length) {
    TRACY_FUNC(sceImeSetText, text, length);
    if (!text)
        return RET_ERROR(SCE_IME_ERROR_INVALID_POINTER);
    if (!emuenv.ime.state)
        return RET_ERROR(SCE_IME_ERROR_NOT_OPENED);
    if (length > emuenv.ime.param.maxTextLength)
        return RET_ERROR(SCE_IME_ERROR_INVALID_PARAM);

    std::u16string new_text;
    new_text.reserve(length);
    for (SceUInt32 i = 0; i < length; i++) {
        const char16_t c = static_cast<char16_t>(text[i]);
        if (c == 0x0A || c == 0x0D || (c >= 0xD800 && c <= 0xDFFF))
            return RET_ERROR(SCE_IME_ERROR_INVALID_TEXT);
        if (c == 0)
            break;
        new_text.push_back(c);
    }

    std::lock_guard lock(emuenv.ime.mutex);
    emuenv.ime.str = new_text;
    emuenv.ime.caretIndex = static_cast<uint32_t>(new_text.length());
    emuenv.ime.edit_text.caretIndex = emuenv.ime.caretIndex;
    emuenv.ime.edit_text.preeditIndex = emuenv.ime.caretIndex;
    emuenv.ime.edit_text.preeditLength = 0;
    emuenv.ime.edit_text.editIndex = 0;
    emuenv.ime.edit_text.editLengthChange = 0;
    emuenv.ime.queue_event(SCE_IME_EVENT_UPDATE_TEXT);

    return 0;
}

EXPORT(SceInt32, sceImeUpdate) {
    TRACY_FUNC(sceImeUpdate);
    if (!emuenv.ime.state)
        return RET_ERROR(SCE_IME_ERROR_NOT_OPENED);

    // Copied under the lock, which is released before the game's handler runs:
    // the handler may call the setters above, which take it.
    uint32_t event_id;
    SceImeEditText text{};
    SceImeRect rect{};
    std::u16string str;
    uint32_t caret = 0;
    uint32_t max_length = 0;
    {
        std::lock_guard lock(emuenv.ime.mutex);
        if (emuenv.ime.open_event_pending) {
            event_id = SCE_IME_EVENT_OPEN;
            emuenv.ime.open_event_pending = false;
        } else if (emuenv.ime.event_id == SCE_IME_EVENT_OPEN) {
            return 0;
        } else {
            event_id = emuenv.ime.event_id;
            emuenv.ime.event_id = emuenv.ime.queued_event_id;
            emuenv.ime.queued_event_id = SCE_IME_EVENT_OPEN;
        }
        text = emuenv.ime.edit_text;
        rect = emuenv.ime.preedit_rect;
        str = emuenv.ime.str;
        caret = emuenv.ime.caretIndex;
        max_length = emuenv.ime.param.maxTextLength;
    }

    // The game's own buffer holds its text (at most maxTextLength characters).
    if (SceWChar16 *const game_text = text.str.get(emuenv.mem)) {
        const size_t count = std::min<size_t>(str.length(), max_length);
        memcpy(game_text, str.c_str(), count * sizeof(SceWChar16));
        game_text[count] = 0;
    }

    Ptr<SceImeEvent> event = Ptr<SceImeEvent>(alloc(emuenv.mem, sizeof(SceImeEvent), "ime_event"));
    SceImeEvent *e = event.get(emuenv.mem);
    if (!e)
        return RET_ERROR(SCE_IME_ERROR_NO_MEMORY);
    memset(e, 0, sizeof(*e));
    e->id = event_id;
    switch (event_id) {
    case SCE_IME_EVENT_OPEN:
        break;
    case SCE_IME_EVENT_UPDATE_CARET:
        e->param.caretIndex = caret;
        break;
    case SCE_IME_EVENT_CHANGE_SIZE:
        e->param.rect = rect;
        break;
    default:
        e->param.text = text;
        break;
    }
    CALL_EXPORT(SceImeEventHandler, emuenv.ime.param.arg, e);
    free(emuenv.mem, event.address());

    return 0;
}
