// SPDX-License-Identifier: GPL-2.0-or-later
// Bloodborne (1.09): the mouse as a pointer in the game's Scaleform menus.
//
// Reverse engineering (addresses are offsets in the 1.09 executable, image at 0x800000000; the
// facts first published in a fork of bloodborne_pc, checked against the executable here):
//  - 0x1acff30 updates one list component each frame it is shown (rdi the component, rsi its
//    input: the first byte is nonzero while the list has the input focus). It is reached through
//    the list class's vtable and five direct calls; one hook at its entry sees them all.
//  - The component: +0x30 its listener (vtable +0x10: cursor moved, with a pointer to the index),
//    +0x70 item count, +0x74 cursor, +0x78 cursor override (>= 0 wins), +0x7c items per line,
//    +0x80 lines, +0x84 scroll within a line, +0x24c line scroll, +0x258 the item provider
//    (vtable +0x18 makes the Scaleform value of item (cell | line << 32)), +0x2b0 wraps around,
//    +0xc8/+0xd0 the type and data of its root value.
//  - 0x1acf6b0 sets the cursor (component, index; 1 when it scrolled), 0x1ad0dd0 scrolls by
//    (lines, cells), 0x1acf0e0 hides every item's cursor.
//  - Scaleform values are 0x80 bytes: +0x30 the value, +0x40 the object interface (vtable +0x18
//    releases), +0x48 the type (& 0x40: managed; & 0x8f == 10: a display object), +0x50 its data
//    (+0x88: the native display object). 0x1adb220 finds a child by path ("Cursor" at 0x4934044,
//    "Widgets/Slider/LeftArrow", ...); a value's own vtable +8 shows or hides it.
//  - Display objects: +0x38 parent, +0x6b flags (0x40 visible), vtable +0x1f0 local bounds
//    (twips, x1 y1 x2 y2); 0x2040 their world matrix (2x4 floats, twips). The stage is 1920x1080
//    pixels, 20 twips each.
//  - 0x5580e38 the menu flow (+0xb11 zero: the title menu; +0xa88: a menu is open; +0xa78: input
//    blocked), 0x5562878 another input block (+0x2e4), 0x5128948 the region (5: Japan, circle
//    confirms), 0x557fc60 the menu sound request (+8 its label: 0x49344e4 the cursor's move).
#include "bloodborne_menu_pointer.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <csetjmp>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <SDL3/SDL.h>

#include "bbgpu.h"
#include "bbport_game_menu.h"
#include "bbport_guest_code_hooks.h"
#include "bbport_overlay.h"
#include "bbport_portrait_remaster.h"
#include "bbport_remo_seam.h"
#include "bbport_toggles.h"
#include "common/types.h"

namespace BbMenuPointer {
namespace {

using Addr = std::uintptr_t;

constexpr Addr ImageBase = 0x800000000ull;
constexpr Addr TextEnd = 0x2be0000;
constexpr Addr CodeEnd = 0x50d96dc;

constexpr Addr ListUpdate = 0x1acff30;
constexpr std::uint8_t ListUpdateEntry[] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57}; // push rbp...
constexpr Addr SetCursorFn = 0x1acf6b0, ScrollByFn = 0x1ad0dd0, HideCursorsFn = 0x1acf0e0;
constexpr Addr FindChildFn = 0x1adb220, WorldMatrixFn = 0x2040;
constexpr Addr CursorName = 0x4934044;
constexpr Addr MenuFlow = 0x5580e38, InputBlock = 0x5562878, Region = 0x5128948;
constexpr Addr MenuSound = 0x557fc60, CursorMoveSound = 0x49344e4;

// SliderComponent (0x1b2c500 ctor, vtable 0x539a090) & ComponentSelectorPanel (vtable 0x539b600):
// covers ALL sliders in Bloodborne — ChrMake Slider_0..N panels, RGB SliderR/G/B pickers,
// and System Options / Brightness Widgets/Slider rows.
constexpr Addr SliderUpdate = 0x1adc970;
constexpr std::uint8_t SliderUpdateEntry[] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57};
constexpr Addr SliderSetValueFn = 0x1adcaa0;
constexpr Addr SliderAdjustSound = 0x493387b;
constexpr Addr SelectorPanelUpdate = 0x1b7a750;
constexpr std::uint8_t SelectorPanelUpdateEntry[] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57};
constexpr Addr ChildContainerRemoveFn = 0x1acdf70;

enum : std::uint32_t {
    Up = 0x10, Right = 0x20, Down = 0x40, Left = 0x80,
    L2 = 0x100, R2 = 0x200, Circle = 0x2000, Cross = 0x4000,
};

/// List component fields.
enum : std::size_t {
    Listener = 0x30, Count = 0x70, Cursor = 0x74, CursorOverride = 0x78, PerLine = 0x7c,
    Lines = 0x80, LineScroll = 0x84, RootType = 0xc8, RootData = 0xd0, Scroll = 0x24c,
    Provider = 0x258, Wraps = 0x2b0,
};

/// BaseComponent / SliderComponent / ComponentSelectorPanel fields (verified in boot.bin 1.09).
enum : std::size_t {
    CompModalA = 0x10,
    CompModalB = 0x40,
    CompChildContainer = 0x48,
    CompActiveChildren = 0x50,
    CompActiveChildCount = 0x98,
    CompRootValue = 0x100, // embedded Scaleform Value (0x60 bytes: +0x48 type, +0x50 data)

    SliderBarValue = 0xa70,
    SliderTextValue = 0xad0,
    SliderLeftArrowValue = 0xb30,
    SliderRightArrowValue = 0xb90,
    SliderMin = 0xbf0,
    SliderMax = 0xbf4,
    SliderCur = 0xbf8,
    SliderStep = 0xbfc,

    PanelMode = 0xa70,
    PanelCursor = 0xa74,
    PanelItemsBegin = 0xa80,
    PanelItemsEnd = 0xa88,
};

Addr At(Addr offset) {
    return ImageBase + offset;
}

/// Copies guest memory; false where nothing is mapped (the runtime's fault recovery).
bool Read(Addr address, void* out, std::size_t size) {
    if (address < 0x10000) {
        return false;
    }
    sigjmp_buf recover;
    if (sigsetjmp(recover, 0)) {
        runtime_fault_recover = nullptr;
        return false;
    }
    runtime_fault_recover = &recover;
    std::atomic_signal_fence(std::memory_order_seq_cst);
    std::memcpy(out, reinterpret_cast<const void*>(address), size);
    std::atomic_signal_fence(std::memory_order_seq_cst);
    runtime_fault_recover = nullptr;
    return true;
}

template <typename T>
T Get(Addr address, T fallback = {}) {
    T value = fallback;
    return Read(address, &value, sizeof(value)) ? value : fallback;
}

template <typename T>
T Field(const std::uint8_t* object, std::size_t offset) {
    T value{};
    std::memcpy(&value, object + offset, sizeof(value));
    return value;
}

/// A function of the game inside its executable text/PLT segment (`0x1000 .. TextEnd`).
/// Many of Bloodborne's menu `std::function` listeners (Inventory, Blood Gems, Equipment, Shop,
/// Storage, Chalices) are frameless tail-call thunks (`mov esi, [rsi]; mov rdi, [rdi+8]; jmp`)
/// without a `push rbp; mov rbp, rsp` prologue, so check the executable segment and readability
/// instead of requiring `55 48 89 e5`.
bool IsGameFunction(Addr address) {
    if (address < At(0x1000) || address >= At(TextEnd)) {
        return false;
    }
    std::uint8_t byte = 0;
    return Read(address, &byte, sizeof(byte));
}

Addr VirtualFunction(Addr object, std::size_t slot_offset) {
    const Addr vtable = Get<Addr>(object);
    if (vtable < At(0x1000) || vtable >= At(0x6000000)) {
        return 0;
    }
    const Addr function = Get<Addr>(vtable + slot_offset);
    return IsGameFunction(function) ? function : 0;
}

std::int64_t NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

/// A Scaleform value the game fills in (released when it goes out of scope).
class Value {
public:
    Value() = default;
    Value(const Value&) = delete;
    Value& operator=(const Value&) = delete;
    ~Value() {
        if (!(Field<std::uint32_t>(bytes, 0x48) & 0x40)) {
            return;
        }
        const Addr object_interface = Field<Addr>(bytes, 0x40);
        if (const Addr release = object_interface ? VirtualFunction(object_interface, 0x18) : 0) {
            using Fn = void(PS4_SYSV_ABI*)(void*, void*, Addr);
            reinterpret_cast<Fn>(release)(reinterpret_cast<void*>(object_interface), bytes + 0x30,
                                          Field<Addr>(bytes, 0x50));
        }
    }
    void* Raw() {
        return bytes;
    }
    /// The native display object, or 0 (not a display object).
    Addr DisplayObject() const {
        if ((Field<std::uint32_t>(bytes, 0x48) & 0x8f) != 10) {
            return 0;
        }
        const Addr data = Field<Addr>(bytes, 0x50);
        return data ? Get<Addr>(data + 0x88) : 0;
    }
    /// Native display object from a Scaleform Value stored inside a guest component (read-only).
    static Addr DisplayObjectAt(Addr value_addr) {
        if (value_addr < 0x10000) {
            return 0;
        }
        if ((Get<std::uint32_t>(value_addr + 0x48) & 0x8f) != 10) {
            return 0;
        }
        const Addr data = Get<Addr>(value_addr + 0x50);
        return data ? Get<Addr>(data + 0x88) : 0;
    }

    /// Its child at `path` ("Cursor", "Widgets/Slider/LeftArrow").
    void Child(const char* path, Value& out) {
        using Fn = void(PS4_SYSV_ABI*)(void*, const void*, const char*, int);
        reinterpret_cast<Fn>(At(FindChildFn))(out.Raw(), bytes, path, 0);
    }
    /// Finds a child of an embedded Scaleform Value at guest address `parent_value_addr`.
    static void ChildOf(Addr parent_value_addr, const char* path, Value& out) {
        if (parent_value_addr < 0x10000) {
            return;
        }
        using Fn = void(PS4_SYSV_ABI*)(void*, const void*, const char*, int);
        reinterpret_cast<Fn>(At(FindChildFn))(out.Raw(),
                                              reinterpret_cast<const void*>(parent_value_addr),
                                              path, 0);
    }
    void SetVisible(bool visible) {
        const Addr vtable = Field<Addr>(bytes, 0);
        const Addr set = vtable ? Get<Addr>(vtable + 8) : 0;
        if (DisplayObject() && IsGameFunction(set)) {
            using Fn = void(PS4_SYSV_ABI*)(void*, int);
            reinterpret_cast<Fn>(set)(bytes, visible ? 1 : 0);
        }
    }

private:
    alignas(16) std::uint8_t bytes[0x80]{};
};

struct Rect {
    float x1, y1, x2, y2;
    float CenterX() const {
        return (x1 + x2) * 0.5f;
    }
};

/// Shown: it and every parent visible.
bool Shown(Addr object) {
    for (int depth = 0; object && depth < 32; ++depth) {
        if (!(Get<std::uint8_t>(object + 0x6b) & 0x40)) {
            return false;
        }
        object = Get<Addr>(object + 0x38);
    }
    return true;
}

/// Stage-space bounding box (in 1920x1080 pixels) of `object`.
bool StageBounds(Addr object, Rect& stage) {
    const Addr get_bounds = VirtualFunction(object, 0x1f0);
    if (!get_bounds) {
        return false;
    }
    alignas(16) const float identity[8] = {1, 0, 0, 0, 0, 1, 0, 0};
    alignas(16) float local[4] = {};
    using BoundsFn = void(PS4_SYSV_ABI*)(float*, void*, const float*);
    reinterpret_cast<BoundsFn>(get_bounds)(local, reinterpret_cast<void*>(object), identity);
    if (!(local[2] > local[0]) || !(local[3] > local[1])) {
        return false;
    }
    alignas(16) float m[8] = {1, 0, 0, 0, 0, 1, 0, 0};
    using MatrixFn = void(PS4_SYSV_ABI*)(void*, float*);
    reinterpret_cast<MatrixFn>(At(WorldMatrixFn))(reinterpret_cast<void*>(object), m);
    constexpr float Twips = 20.0f;
    stage = {1e9f, 1e9f, -1e9f, -1e9f};
    for (const float lx : {local[0], local[2]}) {
        for (const float ly : {local[1], local[3]}) {
            const float sx = (m[0] * lx + m[1] * ly + m[3]) / Twips;
            const float sy = (m[4] * lx + m[5] * ly + m[7]) / Twips;
            stage = {std::min(stage.x1, sx), std::min(stage.y1, sy),
                     std::max(stage.x2, sx), std::max(stage.y2, sy)};
        }
    }
    return stage.x2 > stage.x1 && stage.y2 > stage.y1;
}

/// Whether stage point (x, y) is in the display object (its bounds grown by `grow` pixels);
/// `stage` gets its bounds on the stage.
bool Contains(Addr object, float x, float y, Rect* stage, float grow = 0.0f) {
    const Addr get_bounds = VirtualFunction(object, 0x1f0);
    if (!get_bounds) {
        return false;
    }
    alignas(16) const float identity[8] = {1, 0, 0, 0, 0, 1, 0, 0};
    alignas(16) float local[4] = {};
    using BoundsFn = void(PS4_SYSV_ABI*)(float*, void*, const float*);
    reinterpret_cast<BoundsFn>(get_bounds)(local, reinterpret_cast<void*>(object), identity);
    if (!(local[2] > local[0]) || !(local[3] > local[1])) {
        return false;
    }
    alignas(16) float m[8] = {1, 0, 0, 0, 0, 1, 0, 0};
    using MatrixFn = void(PS4_SYSV_ABI*)(void*, float*);
    reinterpret_cast<MatrixFn>(At(WorldMatrixFn))(reinterpret_cast<void*>(object), m);
    constexpr float Twips = 20.0f;
    if (stage) {
        *stage = {1e9f, 1e9f, -1e9f, -1e9f};
        for (const float lx : {local[0], local[2]}) {
            for (const float ly : {local[1], local[3]}) {
                const float sx = (m[0] * lx + m[1] * ly + m[3]) / Twips;
                const float sy = (m[4] * lx + m[5] * ly + m[7]) / Twips;
                *stage = {std::min(stage->x1, sx), std::min(stage->y1, sy),
                          std::max(stage->x2, sx), std::max(stage->y2, sy)};
            }
        }
    }
    // The point in the object's own space (the inverse of the matrix's 2x2 part).
    const float det = m[0] * m[5] - m[1] * m[4];
    if (std::fabs(det) < 1e-12f) {
        return false;
    }
    const float px = x * Twips - m[3], py = y * Twips - m[7];
    const float lx = (m[5] * px - m[1] * py) / det;
    const float ly = (m[0] * py - m[4] * px) / det;
    const float g = grow * Twips / std::sqrt(std::fabs(det));
    return lx >= local[0] - g && lx <= local[2] + g && ly >= local[1] - g && ly <= local[3] + g;
}

/// A list component of the game.
class List {
public:
    explicit List(std::uint8_t* component) : c{component} {}

    int CursorIndex() const {
        const int forced = Field<std::int32_t>(c, CursorOverride);
        return forced >= 0 ? forced : Field<std::int32_t>(c, Cursor);
    }
    /// A one-line spinner (one item shown of several: left and right change it).
    bool IsSpinner() const {
        return Field<std::int32_t>(c, Lines) == 1 && Field<std::int32_t>(c, PerLine) == 1 &&
               Field<std::int32_t>(c, Count) > 1;
    }
    /// Its root display object (spinners).
    Addr Root() const {
        if ((Field<std::uint32_t>(c, RootType) & 0x8f) != 10) {
            return 0;
        }
        const Addr data = Field<Addr>(c, RootData);
        return data ? Get<Addr>(data + 0x88) : 0;
    }

    /// The shown item under stage point (x, y): its index, or -1; `slot` gets its cell and line.
    int ItemAt(float x, float y, std::uint64_t& slot) {
        const int count = Field<std::int32_t>(c, Count);
        const int per_line = Field<std::int32_t>(c, PerLine);
        const int lines = Field<std::int32_t>(c, Lines);
        if (count <= 0 || per_line <= 0 || lines <= 0 || per_line > 64 || lines > 64 ||
            !MakerReady()) {
            return -1;
        }
        const int stride = lines != 1 ? per_line : std::max(per_line, count);
        const int line_scroll = Field<std::int32_t>(c, Scroll);
        const int cell_scroll = Field<std::int32_t>(c, LineScroll);
        const bool wraps = Field<std::uint8_t>(c, Wraps) != 0;
        int best = -1;
        float best_distance = 0.0f;
        for (int line = 0; line < lines; ++line) {
            for (int cell = 0; cell < per_line; ++cell) {
                int index = (line_scroll + line) * stride + cell_scroll + cell;
                if (wraps) {
                    index %= count;
                }
                if (index < 0 || index >= count) {
                    continue;
                }
                const std::uint64_t at = std::uint32_t(cell) | (std::uint64_t(std::uint32_t(line)) << 32);
                Value item;
                MakeItem(at, item);
                const Addr object = item.DisplayObject();
                if (!object || !Shown(object)) {
                    continue;
                }
                Rect bounds{};
                if (!ItemContains(item, object, x, y, bounds)) {
                    continue;
                }
                const float dx = bounds.CenterX() - x, dy = (bounds.y1 + bounds.y2) * 0.5f - y;
                const float dist = per_line == 1 ? (dy * dy) : (dx * dx + dy * dy);
                if (best < 0 || dist < best_distance) {
                    best = index;
                    best_distance = dist;
                    slot = at;
                }
            }
        }
        return best;
    }

    /// Whether `(x, y)` lies over a System Options `Widgets/Slider` sub-widget of `slot`.
    bool PointOnWidgetsSlider(std::uint64_t slot, float x, float y) {
        if (!MakerReady()) {
            return false;
        }
        Value item;
        MakeItem(slot, item);
        if (!item.DisplayObject()) {
            return false;
        }
        const auto on = [&](const char* path, float grow) {
            Value part;
            item.Child(path, part);
            const Addr object = part.DisplayObject();
            return object && Shown(object) && Contains(object, x, y, nullptr, grow);
        };
        return on("Widgets/Slider/LeftArrow", 14.0f) || on("Widgets/Slider/RightArrow", 14.0f) ||
               on("Widgets/Slider/Bar", 10.0f) || on("Widgets/Slider", 6.0f);
    }

    /// The button a click at (x, y) on item `slot` presses: a slider's arrow or a combo box's
    /// side, else confirm.
    std::uint32_t ClickButton(std::uint64_t slot, float x, float y, std::uint32_t confirm) {
        if (!MakerReady()) {
            return confirm;
        }
        Value item;
        MakeItem(slot, item);
        if (!item.DisplayObject()) {
            return confirm;
        }
        const auto on = [&](const char* path, float grow, Rect* bounds) {
            Value part;
            item.Child(path, part);
            const Addr object = part.DisplayObject();
            return object && Shown(object) && Contains(object, x, y, bounds, grow);
        };
        Rect bounds{};
        if (on("Widgets/Slider/LeftArrow", 14.0f, &bounds)) {
            return Left;
        }
        if (on("Widgets/Slider/RightArrow", 14.0f, &bounds)) {
            return Right;
        }
        if (on("Widgets/Slider/Bar", 0.0f, &bounds)) {
            return x < bounds.CenterX() ? Left : Right;
        }
        if (on("Widgets/ComboBox/LeftItem_0", 14.0f, &bounds)) {
            return Left;
        }
        if (on("Widgets/ComboBox/RightItem_0", 14.0f, &bounds)) {
            return Right;
        }
        if (on("Widgets/ComboBox", 0.0f, &bounds)) {
            return x < bounds.CenterX() ? Left : Right;
        }
        return confirm;
    }

    /// Moves the game's cursor to `index` (item `slot`) as its own input would: the scroll, the
    /// cursor shown, the listener told, the sound. False: it did not move there.
    bool MoveTo(int index, std::uint64_t slot) {
        const int before = CursorIndex();
        if (index == before) {
            return true;
        }
        const int line_scroll = Field<std::int32_t>(c, LineScroll);
        const int scroll = Field<std::int32_t>(c, Scroll);
        using SetCursor = std::int32_t(PS4_SYSV_ABI*)(std::uint8_t*, int);
        const int scrolled = reinterpret_cast<SetCursor>(At(SetCursorFn))(c, index);
        const int d_line = line_scroll - Field<std::int32_t>(c, LineScroll);
        const int d_scroll = scroll - Field<std::int32_t>(c, Scroll);
        if (scrolled == 1 && (d_line || d_scroll)) {
            // The list scrolled to it: back where the pointer is, with the cursor on that item.
            using ScrollBy = void(PS4_SYSV_ABI*)(std::uint8_t*, int, int);
            using HideCursors = void(PS4_SYSV_ABI*)(std::uint8_t*);
            reinterpret_cast<ScrollBy>(At(ScrollByFn))(c, d_line, d_scroll);
            reinterpret_cast<HideCursors>(At(HideCursorsFn))(c);
            if (MakerReady()) {
                Value item, cursor;
                MakeItem(slot, item);
                item.Child(reinterpret_cast<const char*>(At(CursorName)), cursor);
                cursor.SetVisible(true);
            }
        }
        const int now = CursorIndex();
        if (now != before) {
            CursorMoved(now);
        }
        return now == index;
    }

    bool MakeScrollBar(Value& out) {
        const Addr prov = Field<Addr>(c, Provider);
        const Addr vtbl = prov ? Get<Addr>(prov) : 0;
        const Addr fn = vtbl ? Get<Addr>(vtbl + 0x28) : 0;
        if (!IsGameFunction(fn)) {
            return false;
        }
        using Fn = void(PS4_SYSV_ABI*)(void*, void*);
        reinterpret_cast<Fn>(fn)(out.Raw(), reinterpret_cast<void*>(prov));
        return out.DisplayObject() != 0;
    }

    void ScrollLinesTo(int target_scroll) {
        const int count = Field<std::int32_t>(c, Count);
        const int lines = Field<std::int32_t>(c, Lines);
        if (count <= lines || lines <= 0) {
            return;
        }
        target_scroll = std::clamp(target_scroll, 0, count - lines);
        const int cur_scroll = Field<std::int32_t>(c, Scroll);
        const int delta = target_scroll - cur_scroll;
        if (delta == 0) {
            return;
        }
        using ScrollBy = void(PS4_SYSV_ABI*)(std::uint8_t*, int, int);
        using SetCursor = std::int32_t(PS4_SYSV_ABI*)(std::uint8_t*, int);
        using HideCursors = void(PS4_SYSV_ABI*)(std::uint8_t*);
        reinterpret_cast<ScrollBy>(At(ScrollByFn))(c, 0, delta);
        const int new_scroll = Field<std::int32_t>(c, Scroll);
        const int before = CursorIndex();
        const int clamped = std::clamp(before, new_scroll, std::min(count - 1, new_scroll + lines - 1));
        reinterpret_cast<HideCursors>(At(HideCursorsFn))(c);
        if (clamped != before) {
            reinterpret_cast<SetCursor>(At(SetCursorFn))(c, clamped);
            CursorMoved(CursorIndex());
        } else {
            if (MakerReady()) {
                const std::uint64_t rel_slot = std::uint64_t(std::uint32_t(clamped - new_scroll)) << 32;
                Value item, cursor;
                MakeItem(rel_slot, item);
                item.Child(reinterpret_cast<const char*>(At(CursorName)), cursor);
                cursor.SetVisible(true);
            }
            CursorMoved(clamped);
        }
    }

    void ScrollLinesBy(int delta_lines) {
        if (delta_lines != 0) {
            ScrollLinesTo(Field<std::int32_t>(c, Scroll) + delta_lines);
        }
    }

    bool VisibleItemsBounds(int vis_rows, Rect& out) {
        if (!MakerReady() || vis_rows <= 0) {
            return false;
        }
        Rect box{1e9f, 1e9f, -1e9f, -1e9f};
        bool any = false;
        for (int r = 0; r < vis_rows; ++r) {
            Value item;
            MakeItem(std::uint64_t(std::uint32_t(r)) << 32, item);
            const Addr obj = item.DisplayObject();
            Rect ib{};
            if (obj && Shown(obj) && StageBounds(obj, ib)) {
                box.x1 = std::min(box.x1, ib.x1);
                box.y1 = std::min(box.y1, ib.y1);
                box.x2 = std::max(box.x2, ib.x2);
                box.y2 = std::max(box.y2, ib.y2);
                any = true;
            }
        }
        if (any) {
            out = box;
        }
        return any;
    }

private:
    bool MakerReady() {
        provider = Field<Addr>(c, Provider);
        make_item = provider ? VirtualFunction(provider, 0x18) : 0;
        return make_item != 0;
    }
    void MakeItem(std::uint64_t slot, Value& out) {
        using Fn = void(PS4_SYSV_ABI*)(void*, void*, const std::uint64_t*);
        reinterpret_cast<Fn>(make_item)(out.Raw(), reinterpret_cast<void*>(provider), &slot);
    }
    /// The item's own cursor area if it has one, else the item; its combo box, slider and
    /// dropdown current item too, unified into a single full-width row box centered on Text_0.
    bool ItemContains(Value& item, Addr object, float x, float y, Rect& bounds) {
        Value cursor;
        item.Child(reinterpret_cast<const char*>(At(CursorName)), cursor);
        const Addr area = cursor.DisplayObject();
        if (!StageBounds(area ? area : object, bounds)) {
            return false;
        }
        // In Scaleform option/system menus, "Cursor" is a 108px-tall soft glow that overhangs
        // 35..42px into adjacent rows (57px row spacing). Trim vertical bounds around "Text_0"
        // when present so each row's vertical hitbox is centered on its visible text label.
        Value text;
        item.Child("Text_0", text);
        const Addr text_obj = text.DisplayObject();
        Rect tbounds{};
        if (text_obj && Shown(text_obj) && StageBounds(text_obj, tbounds) &&
            tbounds.y2 - tbounds.y1 >= 10.0f) {
            bounds.y1 = std::max(bounds.y1, tbounds.y1 - 13.0f);
            bounds.y2 = std::min(bounds.y2, tbounds.y2 + 13.0f);
        }
        for (const char* path :
             {"Widgets/ComboBox", "Widgets/Slider", "Widgets/DropdownList/CurrentItem"}) {
            Value widget;
            item.Child(path, widget);
            const Addr part = widget.DisplayObject();
            Rect wbounds{};
            if (part && Shown(part) && StageBounds(part, wbounds)) {
                bounds.x1 = std::min(bounds.x1, wbounds.x1);
                bounds.x2 = std::max(bounds.x2, wbounds.x2);
            }
        }
        return x >= bounds.x1 && x <= bounds.x2 && y >= bounds.y1 && y <= bounds.y2;
    }
    void CursorMoved(int index) {
        const Addr listener = Field<Addr>(c, Listener);
        if (const Addr moved = listener ? VirtualFunction(listener, 0x10) : 0) {
            std::int32_t at = index;
            using Fn = void(PS4_SYSV_ABI*)(void*, std::int32_t*);
            reinterpret_cast<Fn>(moved)(reinterpret_cast<void*>(listener), &at);
        }
        // The cursor's sound, unless one is already queued.
        auto* sound = reinterpret_cast<std::int32_t*>(At(MenuSound));
        if (sound[1] <= 0) {
            sound[0] = 0;
            sound[1] = 0;
            *reinterpret_cast<Addr*>(At(MenuSound) + 8) = At(CursorMoveSound);
        }
    }

    std::uint8_t* c;
    Addr provider = 0, make_item = 0;
};

// The pointer (window thread) and its presses (pad thread), for the game's thread.
std::atomic<float> pointer_x{0.0f}, pointer_y{0.0f};
std::atomic<bool> pointer_in{false};
std::atomic<bool> click{false};            ///< a left click not yet used
std::atomic<std::int64_t> click_ms{0};
std::atomic<bool> left_held{false};
std::atomic<std::uint32_t> presses{0};     ///< buttons to press once (pad thread)
std::atomic<int> wheel_steps{0};           ///< queued mouse-wheel notches (+up, -down)
std::atomic<std::uint32_t> repeat_press{0};///< an arrow held under the pointer
std::atomic<bool> pad_steering{false};     ///< the pad's directions are in use: hover waits
std::atomic<std::int64_t> list_focus_ms{0};
std::atomic<std::int64_t> wheel_or_nav_ms{0};
std::atomic<float> nav_anchor_x{0.0f}, nav_anchor_y{0.0f};
std::atomic<bool> nav_hover_locked{false};
std::atomic<const std::uint8_t*> active_sb_drag_list{nullptr};

// Character Creation 3D preview direct 1:1 mouse orbit, wheel zoom & middle-click camera reset.
std::atomic<bool> preview_drag_active{false};
std::atomic<std::uint8_t> preview_drag_btn{0};
std::atomic<float> preview_drag_dist{0.0f};
std::atomic<std::int64_t> last_item_hover_ms{0};

// Native 1:1 LMB click & drag state for Bloodborne's SliderComponent (0x1adc970).
std::atomic<bool> slider_hook_installed{false};
std::atomic<std::uint8_t*> slider_drag_comp{nullptr};
std::atomic<std::int64_t> slider_drag_seen_ms{0};
float slider_drag_x1 = 0.0f;
float slider_drag_x2 = 0.0f;
std::atomic<std::uint8_t*> slider_arrow_comp{nullptr};
std::atomic<int> slider_arrow_dir{0};
std::atomic<std::int64_t> slider_arrow_next_ms{0};

bool IsSliderDragActive() {
    if (!left_held.load(std::memory_order_relaxed)) {
        return false;
    }
    if (!slider_drag_comp.load(std::memory_order_relaxed)) {
        return false;
    }
    return (NowMs() - slider_drag_seen_ms.load(std::memory_order_relaxed)) < 150;
}

void ClearSliderDrag() {
    slider_drag_comp.store(nullptr, std::memory_order_relaxed);
    slider_drag_seen_ms.store(0, std::memory_order_relaxed);
    slider_arrow_comp.store(nullptr, std::memory_order_relaxed);
    slider_arrow_dir.store(0, std::memory_order_relaxed);
}

bool InChrMakePreviewArea(float sx, float sy) {
    if (!BbPortraitRemaster::IsChrMakePreviewActive()) {
        return false;
    }
    if (IsSliderDragActive()) {
        return false;
    }
    // Never steal clicks or wheel while the pointer is over ANY active Scaleform menu list,
    // Origin class selector, slider, preset grid, or scrollbar.
    if (NowMs() - last_item_hover_ms.load(std::memory_order_relaxed) < 120) {
        return false;
    }
    // Across all Character Creation layouts (Contract, Origin, Appearance, Skin Colour, Face
    // Details, Scale Adjustment, RGB Picker), the left and middle UI columns stay within x < 1090
    // and the 3D hero viewport sits on the right (x ~= 1090..1880).
    return sx >= 1090.0f && sx <= 1880.0f && sy >= 40.0f && sy <= 1040.0f;
}

constexpr std::int64_t ClickLifeMs = 250;

bool InputBlocked() {
    const Addr flow = Get<Addr>(At(MenuFlow));
    if (flow && Get<std::uint64_t>(flow + 0xa78)) {
        return true;
    }
    const Addr block = Get<Addr>(At(InputBlock));
    return block && Get<std::uint32_t>(block + 0x2e4);
}

bool IsRemoPlaying() {
    const Addr remo = Get<Addr>(At(BbRemoSeam::Vma::kSprjRemoSingleton));
    if (!remo) {
        return false;
    }
    const Addr man = Get<Addr>(remo + BbRemoSeam::Off::kSprjRemo_ManPtr);
    if (!man) {
        return false;
    }
    const std::uint64_t ins_cnt =
        Get<std::uint64_t>(man + BbRemoSeam::Off::kRemoMan_InsCount, 0u);
    const std::uint8_t flags = Get<std::uint8_t>(man + BbRemoSeam::Off::kRemoMan_Flags, 0u);
    return BbRemoSeam::IsRemoCutscenePlaying(ins_cnt, flags);
}

bool InMenu() {
    const Addr flow = Get<Addr>(At(MenuFlow));
    const Addr menu_man = Get<Addr>(At(InputBlock));
    const bool title = flow && !Get<std::uint8_t>(flow + 0xb11, 1);
    // `MenuFlow + 0xa88` holds the active Scaleform menu/dialog object; `MenuMan + 0x78` is the
    // engine's dedicated SelectMenu / YesNoDialog flag (`eboot.bin 0x1c29a93`, `0x176b8ba`).
    const bool menu = (flow && Get<Addr>(flow + 0xa88)) ||
                      (menu_man && Get<std::uint32_t>(menu_man + 0x78) != 0);
    // The menu object going away is the menu closing: the list-focus tail (400 ms, for pop-up
    // lists that have no menu object) would keep the pointer ~0.4 s over the game after it.
    static std::atomic<bool> had_menu{false};
    if (had_menu.exchange(menu, std::memory_order_relaxed) && !menu) {
        list_focus_ms.store(0, std::memory_order_relaxed);
    }
    const bool video = bbgpu_video_active() != 0;
    const bool remo = IsRemoPlaying();
    BbRemoSeam::SetRemoCutsceneActive(remo);
    const bool focus = NowMs() - list_focus_ms.load(std::memory_order_relaxed) < 400;
    return BbRemoSeam::ShouldWantMenuPointer(title, menu, focus, video, remo);
}

std::uint32_t ConfirmButton() {
    return Get<std::int32_t>(At(Region), -1) == 5 ? Circle : Cross;
}

std::uint32_t BackButton() {
    return ConfirmButton() == Circle ? Cross : Circle;
}

bool TakeClick() {
    if (!click.load(std::memory_order_relaxed)) {
        return false;
    }
    if (NowMs() - click_ms.load(std::memory_order_relaxed) > ClickLifeMs) {
        click.store(false, std::memory_order_relaxed);
        return false;
    }
    return true;
}

/// Where the pointer was over each list the last time it was seen: hovering acts on a move only,
/// so a pointer resting somewhere does not fight the keyboard, the pad, or the mouse wheel.
struct Seen {
    const std::uint8_t* list = nullptr;
    float x = 0.0f, y = 0.0f;
    std::int64_t ms = 0;
    std::uint64_t last_slot = ~0ull;
    int last_cursor = -1;
};
Seen seen[32];
unsigned seen_next = 0;

Seen& GetSeen(const std::uint8_t* list, float x, float y, bool& just_opened) {
    const std::int64_t now = NowMs();
    for (Seen& s : seen) {
        if (s.list == list) {
            just_opened = (now - s.ms > 250);
            if (just_opened) {
                s.x = x;
                s.y = y;
                s.last_slot = ~0ull;
                s.last_cursor = -1;
            }
            s.ms = now;
            return s;
        }
    }
    Seen& s = seen[seen_next++ % 32];
    s = {list, x, y, now, ~0ull, -1};
    just_opened = true;
    return s;
}

std::atomic<const void*> last_updated_list{nullptr};
std::atomic<int> last_post_hover_cursor{-1};
std::atomic<std::int64_t> direct_list_wheel_ms{0};

/// Computes the narrow visual track rect of a Scaleform `ScrollBarV` movieclip.
/// Native Bloodborne `ScrollBarV` containers (Inventory, Storage, Shop, Gems, Attire, etc.)
/// can report a wide root `StageBounds` spanning the entire item list (~770 px), while the
/// actual vertical thumb (`Bar`) and arrows (`ArrowUp`/`ArrowDown` or `GothicUp`/`GothicDown`)
/// occupy a narrow strip along the right edge.
bool ScrollBarTrackRect(Value& sb, Addr sb_obj, Rect& out) {
    Rect root{};
    if (!sb_obj || !Shown(sb_obj) || !StageBounds(sb_obj, root)) {
        return false;
    }
    constexpr float MaxScrollBarWidth = 64.0f;
    bool have_narrow_x = false;
    float x1 = 1e9f, x2 = -1e9f;
    for (const char* child_name : {"Bar", "ArrowUp", "ArrowDown", "GothicUp", "GothicDown"}) {
        Value child;
        sb.Child(child_name, child);
        const Addr co = child.DisplayObject();
        Rect cr{};
        if (co && Shown(co) && StageBounds(co, cr) && (cr.x2 - cr.x1) > 0.5f &&
            (cr.x2 - cr.x1) <= MaxScrollBarWidth) {
            if (!have_narrow_x) {
                x1 = cr.x1;
                x2 = cr.x2;
                have_narrow_x = true;
            } else if (std::fabs(cr.CenterX() - (x1 + x2) * 0.5f) <= MaxScrollBarWidth) {
                x1 = std::min(x1, cr.x1);
                x2 = std::max(x2, cr.x2);
            }
        }
    }
    if (have_narrow_x && (x2 - x1) <= MaxScrollBarWidth) {
        out = {x1, root.y1, x2, root.y2};
        return true;
    }
    if ((root.x2 - root.x1) <= MaxScrollBarWidth) {
        out = root;
        return true;
    }
    return false;
}

/// The game's list update (0x1acff30) is about to run for `component`.
void PS4_SYSV_ABI OnListUpdate(std::uint64_t, const Core::GuestRegisterSnapshot* registers) {
    auto* component = reinterpret_cast<std::uint8_t*>(registers->rdi);
    const auto* input = reinterpret_cast<const std::uint8_t*>(registers->rsi);
    if (!component || InputBlocked()) {
        return;
    }
    // Refresh `list_focus_ms` even when `*input == 0` (e.g. while a sub-widget or modal row holds
    // focus inside an open page) so `InMenu()` never drops and steals the mouse cursor mid-menu.
    list_focus_ms.store(NowMs(), std::memory_order_relaxed);
    if (!input || !*input) {
        return;
    }
    List list{component};
    last_updated_list.store(component, std::memory_order_relaxed);
    last_post_hover_cursor.store(list.CursorIndex(), std::memory_order_relaxed);

    const int count = Field<std::int32_t>(component, Count);
    const int lines = Field<std::int32_t>(component, Lines);
    const int per_line = Field<std::int32_t>(component, PerLine);

    // Track whether a multi-row item list is actively focused on the same frame so clicking a
    // companion horizontal category tab bar (e.g. Inventory/Shop/Storage top tabs) switches tabs
    // cleanly without also firing Confirm (`Cross`) onto the newly-focused tab's first item.
    static const std::uint8_t* last_multi_row_list = nullptr;
    static std::int64_t last_multi_row_ms = 0;
    const std::int64_t update_now_ms = NowMs();
    if (lines > 1) {
        last_multi_row_list = component;
        last_multi_row_ms = update_now_ms;
    }
    const bool is_companion_tab_bar =
        lines == 1 && per_line >= 3 && component != last_multi_row_list &&
        (update_now_ms - last_multi_row_ms) < 60;

    const auto sync_list_scrollbar_arrows = [&]() {
        if (count > lines && lines > 0 && per_line == 1) {
            Value sb;
            if (list.MakeScrollBar(sb)) {
                const int line_scroll = Field<std::int32_t>(component, Scroll);
                const int max_line_scroll = std::max(1, count - lines);
                Value up_v, down_v;
                sb.Child("GothicUp", up_v);
                up_v.SetVisible(line_scroll > 0);
                sb.Child("GothicDown", down_v);
                down_v.SetVisible(line_scroll < max_line_scroll);
            }
        }
    };
    sync_list_scrollbar_arrows();

    if (BbOverlay::CapturesInput() || BbGameMenu::CapturesInput() ||
        BbGameMenu::InCaptureCooldown()) {
        return;
    }
    // While dragging a native SliderComponent (e.g. Brightness / Camera Speed / Volume inside
    // System Options), ignore list hover/clicks so vertical cursor drift never jumps rows.
    if (IsSliderDragActive()) {
        return;
    }

    // Direct 0-latency mouse-wheel navigation for ALL vertical single-column lists (`lines > 1`),
    // both scrollable (`count > lines`: popups, inventory) and single-screen (`count <= lines`:
    // `System`, `Display`, `Effects`, `Environment`, `Language`, `Brightness`, `Network`, Title),
    // independent of `pointer_in` (works even without prior motion or on multi-monitor setups).
    if (!BbGameMenu::DirectWheelScrollActive() && lines > 1 && per_line == 1 && count > 1) {
        direct_list_wheel_ms.store(NowMs(), std::memory_order_relaxed);
        if (const int w = wheel_steps.exchange(0, std::memory_order_relaxed); w != 0) {
            if (count > lines) {
                const int prev_scroll = Field<std::int32_t>(component, Scroll);
                list.ScrollLinesBy(-w);
                const int after_scroll = Field<std::int32_t>(component, Scroll);
                if (after_scroll == prev_scroll) {
                    const int cur = list.CursorIndex();
                    const int next = std::clamp(cur - w, 0, count - 1);
                    const int rel = std::clamp(next - after_scroll, 0, lines - 1);
                    list.MoveTo(next, std::uint64_t(std::uint32_t(rel)) << 32);
                }
                sync_list_scrollbar_arrows();
            } else {
                const int cur = list.CursorIndex();
                const int next = std::clamp(cur - w, 0, count - 1);
                list.MoveTo(next, std::uint64_t(std::uint32_t(next)) << 32);
            }
            last_post_hover_cursor.store(list.CursorIndex(), std::memory_order_relaxed);
            wheel_or_nav_ms.store(NowMs(), std::memory_order_relaxed);
            nav_anchor_x.store(pointer_x.load(std::memory_order_relaxed), std::memory_order_relaxed);
            nav_anchor_y.store(pointer_y.load(std::memory_order_relaxed), std::memory_order_relaxed);
            nav_hover_locked.store(true, std::memory_order_relaxed);
        }
    }

    if (!pointer_in.load(std::memory_order_relaxed) || !bbgpu_menu_cursor_active()) {
        return;
    }
    const float x = pointer_x.load(std::memory_order_relaxed);
    const float y = pointer_y.load(std::memory_order_relaxed);
    if (BbPortraitRemaster::IsChrMakePreviewActive()) {
        std::uint64_t hover_slot = 0;
        bool over_ui = (list.ItemAt(x, y, hover_slot) >= 0);
        if (!over_ui) {
            Rect root_bounds{};
            const Addr root = list.Root();
            // Only treat `list.Root()` as a UI panel guard when it is an actual left/center menu
            // container (NOT a full-screen MovieClip like top-level Appearance that spans across
            // the right-side 3D portrait box at x > 1240).
            if (root && Shown(root) && Contains(root, x, y, &root_bounds) &&
                root_bounds.x2 <= 1240.0f && (root_bounds.x2 - root_bounds.x1) <= 1150.0f) {
                over_ui = true;
            }
        }
        if (over_ui) {
            last_item_hover_ms.store(NowMs(), std::memory_order_relaxed);
        }
    }
    bool just_opened = false;
    Seen& s = GetSeen(component, x, y, just_opened);
    const bool clicked = TakeClick();

    // Scrollbar click/drag for native multi-row lists (`SelectRow` pop-up dropdowns, inventory).
    if (!left_held.load(std::memory_order_relaxed)) {
        active_sb_drag_list.store(nullptr, std::memory_order_relaxed);
    }
    if (!BbGameMenu::DirectWheelScrollActive() && count > lines && lines > 0 && per_line == 1) {
        const int max_line_scroll = std::max(1, count - lines);
        Value sb;
        if (list.MakeScrollBar(sb)) {
            const Addr sb_obj = sb.DisplayObject();
            Rect sb_rect{};
            if (ScrollBarTrackRect(sb, sb_obj, sb_rect)) {
                const float track_y1 = sb_rect.y1 + 16.0f;
                const float track_y2 = sb_rect.y2 - 16.0f;
                const float track_h = std::max(1.0f, track_y2 - track_y1);
                if (active_sb_drag_list.load(std::memory_order_relaxed) == component &&
                    left_held.load(std::memory_order_relaxed)) {
                    click.store(false, std::memory_order_relaxed);
                    const float ratio = std::clamp((y - track_y1) / track_h, 0.0f, 1.0f);
                    list.ScrollLinesTo(
                        std::clamp(int(std::lround(ratio * float(max_line_scroll))), 0, max_line_scroll));
                    last_post_hover_cursor.store(list.CursorIndex(), std::memory_order_relaxed);
                    sync_list_scrollbar_arrows();
                    return;
                }
                std::uint64_t sb_item_slot = 0;
                const bool over_item = list.ItemAt(x, y, sb_item_slot) >= 0;
                const float left_pad = over_item ? 2.0f : 12.0f;
                const bool over_sb = x >= sb_rect.x1 - left_pad && x <= sb_rect.x2 + 18.0f &&
                                     y >= sb_rect.y1 - 12.0f && y <= sb_rect.y2 + 12.0f;
                if (over_sb && BbPortraitRemaster::IsChrMakePreviewActive()) {
                    last_item_hover_ms.store(NowMs(), std::memory_order_relaxed);
                }
                if (clicked && over_sb && click.exchange(false, std::memory_order_relaxed)) {
                    nav_hover_locked.store(false, std::memory_order_relaxed);
                    if (y < track_y1) {
                        list.ScrollLinesBy(-1);
                    } else if (y > track_y2) {
                        list.ScrollLinesBy(+1);
                    } else {
                        active_sb_drag_list.store(component, std::memory_order_relaxed);
                        const float ratio = std::clamp((y - track_y1) / track_h, 0.0f, 1.0f);
                        list.ScrollLinesTo(std::clamp(
                            int(std::lround(ratio * float(max_line_scroll))), 0, max_line_scroll));
                    }
                    last_post_hover_cursor.store(list.CursorIndex(), std::memory_order_relaxed);
                    sync_list_scrollbar_arrows();
                    return;
                }
            }
        }
    }

    if (list.IsSpinner()) {
        // One value shown: a click on its left half goes left, on the right half right.
        Rect bounds{};
        const Addr root = list.Root();
        if (clicked && root && Shown(root) && Contains(root, x, y, &bounds) &&
            click.exchange(false, std::memory_order_relaxed)) {
            presses.fetch_or(x < bounds.CenterX() ? Left : Right, std::memory_order_relaxed);
        }
        return;
    }

    const int cur_cursor = list.CursorIndex();
    if (just_opened) {
        std::uint64_t init_slot = ~0ull;
        if (list.ItemAt(x, y, init_slot) >= 0) {
            s.last_slot = init_slot;
        }
        s.last_cursor = cur_cursor;
        if (!nav_hover_locked.load(std::memory_order_relaxed)) {
            nav_anchor_x.store(x, std::memory_order_relaxed);
            nav_anchor_y.store(y, std::memory_order_relaxed);
        }
    } else if (s.last_cursor >= 0 && cur_cursor != s.last_cursor) {
        // The game's own input (e.g. D-pad or Left Stick on Title/Options/ChrMake) moved the
        // list cursor externally: latch the micro-jitter anchor without blocking intentional mouse
        // sweeps or freezing hover when WASD/Left Stick is held in menus that ignore the stick.
        s.last_cursor = cur_cursor;
        wheel_or_nav_ms.store(NowMs(), std::memory_order_relaxed);
        nav_anchor_x.store(x, std::memory_order_relaxed);
        nav_anchor_y.store(y, std::memory_order_relaxed);
        nav_hover_locked.store(true, std::memory_order_relaxed);
    } else {
        s.last_cursor = cur_cursor;
    }

    const float dx = x - s.x, dy = y - s.y;
    const float move_dist2 = dx * dx + dy * dy;
    // Ignore sub-pixel / 1-2px sensor micro-jitter on the desk.
    const bool moved = !just_opened && move_dist2 >= 3.0f * 3.0f;
    if (moved) {
        s.x = x;
        s.y = y;
    }

    if (!clicked) {
        if (!moved || pad_steering.load(std::memory_order_relaxed)) {
            if (pad_steering.load(std::memory_order_relaxed)) {
                std::uint64_t cur_slot = ~0ull;
                if (list.ItemAt(x, y, cur_slot) >= 0) {
                    s.last_slot = cur_slot;
                }
            }
            return;
        }
        if (nav_hover_locked.load(std::memory_order_relaxed)) {
            const std::int64_t since_nav = NowMs() - wheel_or_nav_ms.load(std::memory_order_relaxed);
            const float adx = x - nav_anchor_x.load(std::memory_order_relaxed);
            const float ady = y - nav_anchor_y.load(std::memory_order_relaxed);
            const float anchor_dist2 = adx * adx + ady * ady;
            if (since_nav < 300 || anchor_dist2 < 18.0f * 18.0f) {
                std::uint64_t cur_slot = ~0ull;
                if (list.ItemAt(x, y, cur_slot) >= 0) {
                    s.last_slot = cur_slot;
                }
                return;
            }
        }
    }

    std::uint64_t slot = 0;
    const int index = list.ItemAt(x, y, slot);
    if (index < 0) {
        return;
    }
    if (!clicked) {
        // Row-slot hysteresis: if the pointer is still sitting inside the same visual row slot
        // it occupied before wheel/key navigation moved the cursor elsewhere, require a large
        // intentional sweep (>= 45 px) before snapping selection back to that row.
        if (slot == s.last_slot && list.CursorIndex() != index) {
            const float adx = x - nav_anchor_x.load(std::memory_order_relaxed);
            const float ady = y - nav_anchor_y.load(std::memory_order_relaxed);
            const float req = nav_hover_locked.load(std::memory_order_relaxed) ? 45.0f : 15.0f;
            if (adx * adx + ady * ady < req * req) {
                return;
            }
        }
        nav_hover_locked.store(false, std::memory_order_relaxed);
    } else {
        nav_hover_locked.store(false, std::memory_order_relaxed);
    }
    const bool on_widgets_slider = clicked && slider_hook_installed.load(std::memory_order_relaxed) &&
                                   list.PointOnWidgetsSlider(slot, x, y);
    if (clicked && !on_widgets_slider) {
        click.store(false, std::memory_order_relaxed);
    }
    s.last_slot = slot;
    static const bool trace = std::getenv("BB_MENU_POINTER_FILE") != nullptr;
    if (trace) {
        std::printf("Menu pointer: list %p item %d (cursor %d)%s\n", static_cast<void*>(component),
                    index, list.CursorIndex(), clicked ? " click" : "");
    }
    const bool ok = list.MoveTo(index, slot);
    const int after_cursor = list.CursorIndex();
    s.last_cursor = after_cursor;
    last_post_hover_cursor.store(after_cursor, std::memory_order_relaxed);
    if (ok && clicked && !is_companion_tab_bar && !on_widgets_slider) {
        const std::uint32_t button = list.ClickButton(slot, x, y, ConfirmButton());
        presses.fetch_or(button, std::memory_order_relaxed);
        // A held click on a slider's arrow keeps moving it.
        if (button == Left || button == Right) {
            repeat_press.store(button, std::memory_order_relaxed);
        }
    }
}

struct SliderGeometry {
    float track_x1 = 0.0f, track_x2 = 0.0f; ///< exact 0%..100% thumb/fill travel endpoints (stage px)
    float grab_x1 = 0.0f, grab_x2 = 0.0f;   ///< clickable track + ornate finial span (stage px)
    float bar_y1 = 0.0f, bar_y2 = 0.0f;
    Rect hit_rect{};
    Rect left_arrow{};
    Rect right_arrow{};
    bool has_left_arrow = false;
    bool has_right_arrow = false;
};

/// Queries an object's local bounds (in local pixels = twips / 20) and its 2x4 Scaleform world
/// matrix (in twips).
bool LocalBoundsAndMatrix(Addr object, float local_px[4], float m[8]) {
    const Addr get_bounds = VirtualFunction(object, 0x1f0);
    if (!get_bounds) {
        return false;
    }
    alignas(16) const float identity[8] = {1, 0, 0, 0, 0, 1, 0, 0};
    alignas(16) float local_twips[4] = {};
    using BoundsFn = void(PS4_SYSV_ABI*)(float*, void*, const float*);
    reinterpret_cast<BoundsFn>(get_bounds)(local_twips, reinterpret_cast<void*>(object), identity);
    if (!(local_twips[2] > local_twips[0]) || !(local_twips[3] > local_twips[1])) {
        return false;
    }
    for (int i = 0; i < 4; ++i) {
        local_px[i] = local_twips[i] / 20.0f;
    }
    m[0] = 1.0f; m[1] = 0.0f; m[2] = 0.0f; m[3] = 0.0f;
    m[4] = 0.0f; m[5] = 1.0f; m[6] = 0.0f; m[7] = 0.0f;
    using MatrixFn = void(PS4_SYSV_ABI*)(void*, float*);
    reinterpret_cast<MatrixFn>(At(WorldMatrixFn))(reinterpret_cast<void*>(object), m);
    return true;
}

/// Computes stage-space track & arrow hitboxes for all four Bloodborne slider `.gfx` assets
/// (exact local coordinates verified from `CUSA03173/dvdroot_ps4/menu/*.gfx`):
///  - `chrmake_multislider.gfx` (`Slider_0..6`): `Bar` local X `[0, 428.6]`, thumb center `[35.0, 394.4]`.
///  - `slider.gfx` (single slider): `Bar` local X `[0, 499.1]`, thumb center `[39.0, 462.1]`.
///  - `colorselect.gfx` (`SliderR/G/B`): masked fill shifts `local_x1 < 0`; visible track `[0, 255.0]`.
///  - `optionsetting.gfx` (`Widgets/Slider`): masked fill shifts `local_x1 < 0`; visible track `[0, 305.0]`.
bool ComputeSliderGeometryFromObjects(Addr root_obj, Addr bar_obj, Addr left_obj, Addr right_obj,
                                      SliderGeometry& g) {
    const bool visible = (bar_obj && Shown(bar_obj)) || (root_obj && Shown(root_obj));
    if (!visible) {
        return false;
    }
    Rect la{}, ra{}, bar_r{}, root_r{};
    const bool has_la = left_obj && StageBounds(left_obj, la);
    const bool has_ra = right_obj && StageBounds(right_obj, ra);
    const bool has_bar = bar_obj && StageBounds(bar_obj, bar_r);
    const bool has_root = root_obj && StageBounds(root_obj, root_r);

    float local_px[4] = {};
    float m[8] = {};
    if (bar_obj && LocalBoundsAndMatrix(bar_obj, local_px, m)) {
        const float lx1 = local_px[0];
        const float lx2 = local_px[2];
        const float lw = lx2 - lx1;
        const float ly_mid = (local_px[1] + local_px[3]) * 0.5f;
        const auto to_stage_x = [&](float lx) {
            return m[0] * lx + m[1] * ly_mid + (m[3] / 20.0f);
        };

        float track_lx1 = lx1;
        float track_lx2 = lx2;
        float grab_lx1 = lx1;
        float grab_lx2 = lx2;

        if (lx1 < -1.0f && lx2 > 20.0f) {
            // Masked sliding fill bar (`colorselect.gfx` RGB or `optionsetting.gfx` Options/Brightness):
            // the moving fill extends left of `x = 0` under a mask spanning `[0, mask_w]`.
            track_lx1 = 0.0f;
            track_lx2 = (has_la && has_ra && lx2 > 290.0f) ? (lx2 - 2.75f) : lx2;
            grab_lx1 = 0.0f;
            grab_lx2 = lx2;
        } else if (!has_la && !has_ra && lw > 120.0f) {
            // Ornate finial + horizontal rail (`chrmake_multislider.gfx` or `slider.gfx`):
            // inset past the ~36 px decorative finials to the exact frame 1..100 thumb centers.
            if (lw >= 400.0f && lw <= 460.0f) {
                track_lx1 = lx1 + 35.0f;
                track_lx2 = lx1 + 394.4f;
            } else if (lw > 460.0f && lw <= 540.0f) {
                track_lx1 = lx1 + 39.0f;
                track_lx2 = lx1 + 462.1f;
            } else {
                const float inset = std::min(lw * 0.08f, 38.0f);
                track_lx1 = lx1 + inset;
                track_lx2 = lx2 - inset;
            }
            grab_lx1 = lx1;
            grab_lx2 = lx2;
        }

        const float sx1 = to_stage_x(track_lx1);
        const float sx2 = to_stage_x(track_lx2);
        const float gx1 = to_stage_x(grab_lx1);
        const float gx2 = to_stage_x(grab_lx2);
        g.track_x1 = std::min(sx1, sx2);
        g.track_x2 = std::max(sx1, sx2);
        g.grab_x1 = std::min(gx1, gx2);
        g.grab_x2 = std::max(gx1, gx2);
        if (!(g.track_x2 - g.track_x1 > 10.0f)) {
            return false;
        }
    } else if (has_la && has_ra && (ra.x1 - la.x2) > 20.0f) {
        g.track_x1 = g.grab_x1 = la.x2;
        g.track_x2 = g.grab_x2 = ra.x1;
    } else if (has_root && (root_r.x2 - root_r.x1) > 40.0f) {
        g.track_x1 = g.grab_x1 = root_r.x1 + 20.0f;
        g.track_x2 = g.grab_x2 = root_r.x2 - 20.0f;
    } else {
        return false;
    }

    float y1 = 1e9f, y2 = -1e9f;
    if (has_bar) {
        y1 = std::min(y1, bar_r.y1);
        y2 = std::max(y2, bar_r.y2);
    }
    if (has_la) {
        y1 = std::min(y1, la.y1);
        y2 = std::max(y2, la.y2);
    }
    if (has_ra) {
        y1 = std::min(y1, ra.y1);
        y2 = std::max(y2, ra.y2);
    }
    if (!(y2 > y1)) {
        if (!has_root) {
            return false;
        }
        y1 = root_r.y1;
        y2 = root_r.y2;
    }
    g.bar_y1 = y1;
    g.bar_y2 = y2;
    g.left_arrow = la;
    g.right_arrow = ra;
    g.has_left_arrow = has_la;
    g.has_right_arrow = has_ra;

    // Expand vertical hit band generously over the slider bar and its row label, bounded by the
    // slider's own root clip when reasonable (ChrMake slider rows are ~65-80 px tall).
    float row_y1 = y1 - 24.0f;
    float row_y2 = y2 + 14.0f;
    if (has_root && (root_r.y2 - root_r.y1) >= 16.0f && (root_r.y2 - root_r.y1) <= 115.0f) {
        row_y1 = std::min(row_y1, root_r.y1);
        row_y2 = std::max(row_y2, root_r.y2);
    }
    const float x1 = has_la ? std::min(g.grab_x1, la.x1) : g.grab_x1;
    const float x2 = has_ra ? std::max(g.grab_x2, ra.x2) : g.grab_x2;
    g.hit_rect = {x1 - 14.0f, row_y1, x2 + 14.0f, row_y2};
    return true;
}

bool ComputeSliderGeometry(const std::uint8_t* slider, SliderGeometry& g) {
    const Addr base = reinterpret_cast<Addr>(slider);
    return ComputeSliderGeometryFromObjects(
        Value::DisplayObjectAt(base + CompRootValue),
        Value::DisplayObjectAt(base + SliderBarValue),
        Value::DisplayObjectAt(base + SliderLeftArrowValue),
        Value::DisplayObjectAt(base + SliderRightArrowValue), g);
}

/// Calls Bloodborne's native `SliderComponent::SetValue` (`0x1adcaa0`): clamps, updates `Text_0`
/// and `Bar` timeline frame, invokes the `+0xc20` change callback (live 3D FaceGen / RGB / Option
/// update), and queues a rate-limited slider tick sound (`0x190`).
void CallSliderSetValue(std::uint8_t* slider, int target_val, bool allow_sound) {
    const int min_v = Field<std::int32_t>(slider, SliderMin);
    const int max_v = Field<std::int32_t>(slider, SliderMax);
    const int step = std::max(1, Field<std::int32_t>(slider, SliderStep));
    if (max_v <= min_v) {
        return;
    }
    int snapped =
        min_v + static_cast<int>(std::lround(double(target_val - min_v) / double(step))) * step;
    snapped = std::clamp(snapped, min_v, max_v);
    if (snapped == Field<std::int32_t>(slider, SliderCur)) {
        return;
    }
    static std::int64_t last_sound_ms = 0;
    const std::int64_t now = NowMs();
    std::int64_t sound_id = -1;
    if (allow_sound && (now - last_sound_ms) >= 55) {
        sound_id = 0x190;
        last_sound_ms = now;
    }
    using Fn = void(PS4_SYSV_ABI*)(void*, int, int, std::int64_t, const char*);
    reinterpret_cast<Fn>(At(SliderSetValueFn))(
        slider, snapped, 1 /*fire_callback*/, sound_id,
        reinterpret_cast<const char*>(At(SliderAdjustSound)));
}

int SliderValueFromX(const std::uint8_t* slider, float x, float x1, float x2) {
    const int min_v = Field<std::int32_t>(slider, SliderMin);
    const int max_v = Field<std::int32_t>(slider, SliderMax);
    const float span = std::max(1.0f, x2 - x1);
    const float t = std::clamp((x - x1) / span, 0.0f, 1.0f);
    return min_v + static_cast<int>(std::lround(double(t) * double(max_v - min_v)));
}

/// Switches focus on a `ComponentSelectorPanel` (`0x1b7a750`: ChrMake multi-slider lists and RGB
/// color pickers) to `new_idx`, replicating `0x1b7a869..0x1b7aa38` exactly.
void SelectPanelItem(std::uint8_t* panel, Addr items_begin, int count, int new_idx) {
    if (new_idx < 0 || new_idx >= count) {
        return;
    }
    const int old_idx = Field<std::int32_t>(panel, PanelCursor);
    if (new_idx == old_idx) {
        return;
    }
    std::memcpy(panel + PanelCursor, &new_idx, sizeof(new_idx));

    if (Field<std::int32_t>(panel, PanelMode) == 0) {
        const Addr old_item =
            (old_idx >= 0 && old_idx < count) ? Get<Addr>(items_begin + std::size_t(old_idx) * 8) : 0;
        if (old_item) {
            using RemoveFn = void(PS4_SYSV_ABI*)(void*, void*);
            reinterpret_cast<RemoveFn>(At(ChildContainerRemoveFn))(
                panel + CompChildContainer, reinterpret_cast<void*>(old_item));
        }
        const Addr new_item = Get<Addr>(items_begin + std::size_t(new_idx) * 8);
        if (new_item) {
            const Addr arr_base = reinterpret_cast<Addr>(panel + CompActiveChildren);
            const std::size_t pad = (0ull - arr_base) & 7ull;
            auto* slots = reinterpret_cast<Addr*>(arr_base + pad);
            auto* active_count = reinterpret_cast<std::uint64_t*>(panel + CompActiveChildCount);
            bool already = false;
            for (std::uint64_t k = 0; k < *active_count && k < 8; ++k) {
                if (slots[k] == new_item) {
                    already = true;
                    break;
                }
            }
            if (!already && *active_count < 8) {
                slots[*active_count] = new_item;
                ++(*active_count);
            }
        }
    }

    const auto* cursor_name = reinterpret_cast<const char*>(At(CursorName));
    for (int i = 0; i < count; ++i) {
        const Addr item_addr = Get<Addr>(items_begin + std::size_t(i) * 8);
        if (!item_addr) {
            continue;
        }
        Value cursor;
        Value::ChildOf(item_addr + CompRootValue, cursor_name, cursor);
        cursor.SetVisible(i == new_idx);
    }

    auto* sound = reinterpret_cast<std::int32_t*>(At(MenuSound));
    if (sound[1] <= 0) {
        sound[0] = 0;
        sound[1] = 0;
        *reinterpret_cast<Addr*>(At(MenuSound) + 8) = At(CursorMoveSound);
    }
}

/// Computes stage-space bounds for a child item of `ComponentSelectorPanel`.
bool SelectorItemBounds(Addr item_addr, Rect& out) {
    if (item_addr < 0x10000) {
        return false;
    }
    const Addr root_obj = Value::DisplayObjectAt(item_addr + CompRootValue);
    if (!root_obj || !Shown(root_obj)) {
        return false;
    }
    Value cursor;
    Value::ChildOf(item_addr + CompRootValue, reinterpret_cast<const char*>(At(CursorName)), cursor);
    const Addr cur_obj = cursor.DisplayObject();
    if (cur_obj && StageBounds(cur_obj, out) && (out.x2 - out.x1) > 20.0f &&
        (out.y2 - out.y1) > 10.0f) {
        return true;
    }
    return StageBounds(root_obj, out);
}

/// Pre-hook on `ComponentSelectorPanel::Update` (`0x1b7a750`): hover, click-to-focus (passing the
/// click straight through to `OnSliderUpdate` on the same frame!), and mouse-wheel navigation for
/// ChrMake multi-slider panels (`Slider_0..N`) and RGB color pickers (`SliderR/G/B`).
void PS4_SYSV_ABI OnComponentSelectorUpdate(std::uint64_t,
                                            const Core::GuestRegisterSnapshot* registers) {
    auto* panel = reinterpret_cast<std::uint8_t*>(registers->rdi);
    const auto* input = reinterpret_cast<const std::uint8_t*>(registers->rsi);
    if (!panel || InputBlocked()) {
        return;
    }
    list_focus_ms.store(NowMs(), std::memory_order_relaxed);
    if (!input || !*input) {
        return;
    }
    if (Field<Addr>(panel, CompModalA) != 0 || Field<Addr>(panel, CompModalB) != 0) {
        return;
    }
    if (BbOverlay::CapturesInput() || BbGameMenu::CapturesInput() ||
        BbGameMenu::InCaptureCooldown()) {
        return;
    }
    const Addr items_begin = Field<Addr>(panel, PanelItemsBegin);
    const Addr items_end = Field<Addr>(panel, PanelItemsEnd);
    if (items_begin < 0x10000 || items_end <= items_begin || ((items_end - items_begin) & 7) != 0) {
        return;
    }
    const int count = static_cast<int>((items_end - items_begin) / 8);
    if (count <= 0 || count > 32) {
        return;
    }
    const int cur = Field<std::int32_t>(panel, PanelCursor);

    // Direct 0-latency mouse wheel steps up/down between sliders in the panel.
    if (count > 1 && !IsSliderDragActive() && !BbGameMenu::DirectWheelScrollActive()) {
        direct_list_wheel_ms.store(NowMs(), std::memory_order_relaxed);
        if (const int w = wheel_steps.exchange(0, std::memory_order_relaxed); w != 0) {
            const int next = std::clamp(cur - w, 0, count - 1);
            SelectPanelItem(panel, items_begin, count, next);
            wheel_or_nav_ms.store(NowMs(), std::memory_order_relaxed);
            nav_anchor_x.store(pointer_x.load(std::memory_order_relaxed),
                               std::memory_order_relaxed);
            nav_anchor_y.store(pointer_y.load(std::memory_order_relaxed),
                               std::memory_order_relaxed);
            nav_hover_locked.store(true, std::memory_order_relaxed);
        }
    }

    if (!pointer_in.load(std::memory_order_relaxed) || !bbgpu_menu_cursor_active()) {
        return;
    }
    const float x = pointer_x.load(std::memory_order_relaxed);
    const float y = pointer_y.load(std::memory_order_relaxed);

    Rect panel_bounds{1e9f, 1e9f, -1e9f, -1e9f};
    bool have_any = false;
    int hit_idx = -1;
    float best_dy = 1e9f;
    for (int i = 0; i < count; ++i) {
        const Addr item_addr = Get<Addr>(items_begin + std::size_t(i) * 8);
        Rect r{};
        if (!SelectorItemBounds(item_addr, r)) {
            continue;
        }
        panel_bounds = {std::min(panel_bounds.x1, r.x1), std::min(panel_bounds.y1, r.y1),
                        std::max(panel_bounds.x2, r.x2), std::max(panel_bounds.y2, r.y2)};
        have_any = true;
        if (x >= r.x1 - 12.0f && x <= r.x2 + 12.0f && y >= r.y1 - 4.0f && y <= r.y2 + 4.0f) {
            const float dy = std::fabs((r.y1 + r.y2) * 0.5f - y);
            if (hit_idx < 0 || dy < best_dy) {
                hit_idx = i;
                best_dy = dy;
            }
        }
    }
    if (have_any && x >= panel_bounds.x1 - 18.0f && x <= panel_bounds.x2 + 18.0f &&
        y >= panel_bounds.y1 - 14.0f && y <= panel_bounds.y2 + 14.0f) {
        last_item_hover_ms.store(NowMs(), std::memory_order_relaxed);
    }

    // Never switch rows while the user is actively dragging a slider bar.
    if (IsSliderDragActive()) {
        return;
    }

    bool just_opened = false;
    Seen& s = GetSeen(panel, x, y, just_opened);
    const bool clicked = TakeClick();
    if (just_opened) {
        s.last_slot = hit_idx >= 0 ? static_cast<std::uint64_t>(hit_idx) : ~0ull;
        s.last_cursor = cur;
        if (!nav_hover_locked.load(std::memory_order_relaxed)) {
            nav_anchor_x.store(x, std::memory_order_relaxed);
            nav_anchor_y.store(y, std::memory_order_relaxed);
        }
    } else if (s.last_cursor >= 0 && cur != s.last_cursor) {
        s.last_cursor = cur;
        wheel_or_nav_ms.store(NowMs(), std::memory_order_relaxed);
        nav_anchor_x.store(x, std::memory_order_relaxed);
        nav_anchor_y.store(y, std::memory_order_relaxed);
        nav_hover_locked.store(true, std::memory_order_relaxed);
    } else {
        s.last_cursor = cur;
    }
    const float dx = x - s.x, dy = y - s.y;
    const bool moved = !just_opened && (dx * dx + dy * dy) >= 3.0f * 3.0f;
    if (moved) {
        s.x = x;
        s.y = y;
    }

    if (hit_idx < 0) {
        return;
    }
    if (clicked) {
        nav_hover_locked.store(false, std::memory_order_relaxed);
        s.last_slot = static_cast<std::uint64_t>(hit_idx);
        s.last_cursor = hit_idx;
        // Focus the clicked row NOW (leaving `click = true`) so `BaseComponent::Update` invokes
        // this row's `SliderComponent::Update` immediately on the exact same frame!
        SelectPanelItem(panel, items_begin, count, hit_idx);
        return;
    }
    if (!moved || pad_steering.load(std::memory_order_relaxed)) {
        if (pad_steering.load(std::memory_order_relaxed)) {
            s.last_slot = static_cast<std::uint64_t>(hit_idx);
        }
        return;
    }
    if (nav_hover_locked.load(std::memory_order_relaxed)) {
        const std::int64_t since_nav = NowMs() - wheel_or_nav_ms.load(std::memory_order_relaxed);
        const float adx = x - nav_anchor_x.load(std::memory_order_relaxed);
        const float ady = y - nav_anchor_y.load(std::memory_order_relaxed);
        if (since_nav < 300 || (adx * adx + ady * ady) < 18.0f * 18.0f) {
            s.last_slot = static_cast<std::uint64_t>(hit_idx);
            return;
        }
    }
    if (static_cast<std::uint64_t>(hit_idx) == s.last_slot && cur != hit_idx) {
        const float adx = x - nav_anchor_x.load(std::memory_order_relaxed);
        const float ady = y - nav_anchor_y.load(std::memory_order_relaxed);
        const float req = nav_hover_locked.load(std::memory_order_relaxed) ? 45.0f : 15.0f;
        if (adx * adx + ady * ady < req * req) {
            return;
        }
    }
    nav_hover_locked.store(false, std::memory_order_relaxed);
    s.last_slot = static_cast<std::uint64_t>(hit_idx);
    s.last_cursor = hit_idx;
    SelectPanelItem(panel, items_begin, count, hit_idx);
}

/// Pre-hook on `SliderComponent::Update` (`0x1adc970`): native 1:1 LMB click & smooth sticky drag
/// plus arrow click/hold-repeat for ALL sliders in Bloodborne (ChrMake `Slider_0..N`, RGB
/// `SliderR/G/B`, and System Options / Brightness `Widgets/Slider`).
void PS4_SYSV_ABI OnSliderUpdate(std::uint64_t, const Core::GuestRegisterSnapshot* registers) {
    auto* slider = reinterpret_cast<std::uint8_t*>(registers->rdi);
    const auto* input = reinterpret_cast<const std::uint8_t*>(registers->rsi);
    if (!slider || InputBlocked()) {
        ClearSliderDrag();
        return;
    }
    list_focus_ms.store(NowMs(), std::memory_order_relaxed);
    if (!input || !*input) {
        if (slider_drag_comp.load(std::memory_order_relaxed) == slider) {
            ClearSliderDrag();
        }
        return;
    }
    if (BbOverlay::CapturesInput() || BbGameMenu::CapturesInput() ||
        BbGameMenu::InCaptureCooldown()) {
        ClearSliderDrag();
        return;
    }
    if (!left_held.load(std::memory_order_relaxed)) {
        if (slider_drag_comp.load(std::memory_order_relaxed) == slider) {
            ClearSliderDrag();
        }
        if (slider_arrow_comp.load(std::memory_order_relaxed) == slider) {
            slider_arrow_comp.store(nullptr, std::memory_order_relaxed);
            slider_arrow_dir.store(0, std::memory_order_relaxed);
        }
    }
    if (!pointer_in.load(std::memory_order_relaxed) || !bbgpu_menu_cursor_active()) {
        return;
    }

    SliderGeometry g{};
    if (!ComputeSliderGeometry(slider, g)) {
        return;
    }
    const float x = pointer_x.load(std::memory_order_relaxed);
    const float y = pointer_y.load(std::memory_order_relaxed);
    const std::int64_t now = NowMs();

    const bool over_slider = x >= g.hit_rect.x1 && x <= g.hit_rect.x2 && y >= g.hit_rect.y1 &&
                             y <= g.hit_rect.y2;
    if (over_slider) {
        last_item_hover_ms.store(now, std::memory_order_relaxed);
    }

    // Active sticky drag: track mouse X 1:1 even if the cursor drifts vertically or past 0%/100%.
    if (slider_drag_comp.load(std::memory_order_relaxed) == slider &&
        left_held.load(std::memory_order_relaxed)) {
        click.store(false, std::memory_order_relaxed);
        slider_drag_seen_ms.store(now, std::memory_order_relaxed);
        slider_drag_x1 = g.track_x1;
        slider_drag_x2 = g.track_x2;
        last_item_hover_ms.store(now, std::memory_order_relaxed);
        const int target = SliderValueFromX(slider, x, slider_drag_x1, slider_drag_x2);
        CallSliderSetValue(slider, target, true);
        return;
    }

    // Active arrow hold-repeat: holding LMB on `<` or `>` smoothly steps by +/-step.
    if (slider_arrow_comp.load(std::memory_order_relaxed) == slider &&
        slider_arrow_dir.load(std::memory_order_relaxed) != 0 &&
        left_held.load(std::memory_order_relaxed)) {
        if (now >= slider_arrow_next_ms.load(std::memory_order_relaxed)) {
            const int cur = Field<std::int32_t>(slider, SliderCur);
            const int step = std::max(1, Field<std::int32_t>(slider, SliderStep));
            CallSliderSetValue(slider, cur + slider_arrow_dir.load(std::memory_order_relaxed) * step,
                               true);
            slider_arrow_next_ms.store(now + 50, std::memory_order_relaxed);
        }
        return;
    }

    const bool clicked = TakeClick();
    if (!clicked || !over_slider) {
        return;
    }

    const bool on_left = g.has_left_arrow && x >= g.left_arrow.x1 - 12.0f &&
                         x <= g.left_arrow.x2 + 2.0f && y >= g.left_arrow.y1 - 8.0f &&
                         y <= g.left_arrow.y2 + 8.0f;
    const bool on_right = g.has_right_arrow && x >= g.right_arrow.x1 - 2.0f &&
                          x <= g.right_arrow.x2 + 12.0f && y >= g.right_arrow.y1 - 8.0f &&
                          y <= g.right_arrow.y2 + 8.0f;
    if (on_left || on_right) {
        if (!click.exchange(false, std::memory_order_relaxed)) {
            return;
        }
        nav_hover_locked.store(false, std::memory_order_relaxed);
        const int dir = on_left ? -1 : 1;
        const int cur = Field<std::int32_t>(slider, SliderCur);
        const int step = std::max(1, Field<std::int32_t>(slider, SliderStep));
        CallSliderSetValue(slider, cur + dir * step, true);
        slider_arrow_comp.store(slider, std::memory_order_relaxed);
        slider_arrow_dir.store(dir, std::memory_order_relaxed);
        slider_arrow_next_ms.store(now + 320, std::memory_order_relaxed);
        return;
    }

    if (x >= g.grab_x1 - 4.0f && x <= g.grab_x2 + 4.0f) {
        if (!click.exchange(false, std::memory_order_relaxed)) {
            return;
        }
        nav_hover_locked.store(false, std::memory_order_relaxed);
        slider_drag_x1 = g.track_x1;
        slider_drag_x2 = g.track_x2;
        slider_drag_comp.store(slider, std::memory_order_relaxed);
        slider_drag_seen_ms.store(now, std::memory_order_relaxed);
        const int target = SliderValueFromX(slider, x, slider_drag_x1, slider_drag_x2);
        CallSliderSetValue(slider, target, true);
    }
}

/// Window coordinates to the stage's (1920x1080, centred in the shown frame, scaled by height).
void SetPointer(SDL_Window* window, float wx, float wy) {
    int w = 0, h = 0;
    SDL_GetWindowSize(window, &w, &h);
    if (w <= 0 || h <= 0) {
        return;
    }
    const float aspect = std::max(bbgpu_frame_aspect(), 0.1f);
    const float frame_h = std::min(float(h), float(w) / aspect);
    const float frame_w = frame_h * aspect;
    // Scaleform ShowAll fits 1920x1080 proportionally inside frame_w x frame_h (width-limited on 4:3/16:10).
    const float scale = std::min(frame_w / 1920.0f, frame_h / 1080.0f);
    pointer_x.store((wx - w * 0.5f) / scale + 960.0f, std::memory_order_relaxed);
    pointer_y.store((wy - h * 0.5f) / scale + 540.0f, std::memory_order_relaxed);
    pointer_in.store(true, std::memory_order_relaxed);
}

int PointerWanted() {
    // BB_MENU_POINTER_LOG=1: each of the signals InMenu is made of, with the time of every change.
    static const bool log = [] {
        const char* env = std::getenv("BB_MENU_POINTER_LOG");
        return env && env[0] == '1';
    }();
    if (log) {
        static int last = -1;
        const Addr flow = Get<Addr>(At(MenuFlow));
        const int title = flow && !Get<std::uint8_t>(flow + 0xb11, 1);
        const int object = flow && Get<Addr>(flow + 0xa88) ? 1 : 0;
        const int focus = NowMs() - list_focus_ms.load(std::memory_order_relaxed) < 400;
        const int video = bbgpu_video_active() != 0 ? 1 : 0;
        const int remo = IsRemoPlaying() ? 1 : 0;
        const int state = title | object << 1 | focus << 2 | video << 3 | remo << 4;
        if (state != last) {
            last = state;
            std::printf("Menu pointer signals at %lld ms: title %d, menu object %d, list focus %d, video %d, remo %d\n",
                        static_cast<long long>(NowMs()), title, object, focus, video, remo);
        }
    }
    const bool menu = InMenu();
    static bool was = false;
    if (menu != was) {
        was = menu;
        if (log) {
            std::printf("Menu pointer: %s\n", menu ? "a game menu is open (pointer)" : "menus closed");
        }
    }
    return menu ? 1 : 0;
}

/// The window's events (window thread): the pointer, and in a game menu its clicks and wheel.
int OnEvent(const void* sdl_event, void* sdl_window) {
    const auto& event = *static_cast<const SDL_Event*>(sdl_event);
    auto* window = static_cast<SDL_Window*>(sdl_window);
    switch (event.type) {
    case SDL_EVENT_MOUSE_MOTION:
        if (!bbgpu_mouse_captured()) {
            if (!bbgpu_menu_cursor_active()) {
                pointer_in.store(false, std::memory_order_relaxed);
                return 0;
            }
            const float prev_x = pointer_x.load(std::memory_order_relaxed);
            const float prev_y = pointer_y.load(std::memory_order_relaxed);
            const bool had_ptr = pointer_in.load(std::memory_order_relaxed);
            SetPointer(window, event.motion.x, event.motion.y);
            if (preview_drag_active.load(std::memory_order_relaxed) && had_ptr) {
                const float dx_stage = pointer_x.load(std::memory_order_relaxed) - prev_x;
                const float dy_stage = pointer_y.load(std::memory_order_relaxed) - prev_y;
                const float moved = preview_drag_dist.load(std::memory_order_relaxed) +
                                    std::hypot(dx_stage, dy_stage);
                preview_drag_dist.store(moved, std::memory_order_relaxed);
                if (preview_drag_btn.load(std::memory_order_relaxed) == SDL_BUTTON_MIDDLE) {
                    // Hold MMB + drag pans the camera's orbit pivot (target XYZ); tiny jitters
                    // (< 4 stage-px) are ignored so a quick MMB click still resets cleanly.
                    if (moved >= 4.0f) {
                        BbPortraitRemaster::AddChrMakeMousePan(dx_stage, dy_stage);
                    }
                } else {
                    BbPortraitRemaster::AddChrMakeMouseRotate(dx_stage, dy_stage);
                }
            }
        }
        return 0;
    case SDL_EVENT_WINDOW_MOUSE_LEAVE:
        pointer_in.store(false, std::memory_order_relaxed);
        return 0;
    case SDL_EVENT_KEY_DOWN:
        if (event.key.key == SDLK_ESCAPE || event.key.key == SDLK_RETURN ||
            event.key.key == SDLK_KP_ENTER) {
            wheel_steps.store(0, std::memory_order_relaxed);
        }
        return 0;
    default:
        break;
    }
    if (BbGameMenu::CapturesInput() && event.type == SDL_EVENT_MOUSE_WHEEL) {
        const float notches =
            event.wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -event.wheel.y : event.wheel.y;
        if (notches != 0.0f) {
            BbGameMenu::NotifyWheelCapture(notches > 0.0f ? 1 : -1);
        }
        return 1;
    }
    const bool ours = !bbgpu_mouse_captured() && bbgpu_menu_cursor_active() != 0 &&
                      !BbOverlay::InputSuppressed() &&
                      !BbGameMenu::CapturesInput() && !BbGameMenu::InCaptureCooldown() && InMenu();
    if (event.type == SDL_EVENT_MOUSE_BUTTON_UP) {
        bool consumed_preview = false;
        if (preview_drag_active.load(std::memory_order_relaxed) &&
            event.button.button == preview_drag_btn.load(std::memory_order_relaxed)) {
            const float moved = preview_drag_dist.exchange(0.0f, std::memory_order_relaxed);
            preview_drag_active.store(false, std::memory_order_relaxed);
            preview_drag_btn.store(0, std::memory_order_relaxed);
            if (event.button.button == SDL_BUTTON_MIDDLE && moved < 6.0f &&
                BbPortraitRemaster::IsChrMakePreviewActive()) {
                BbPortraitRemaster::RequestChrMakeCameraReset();
            }
            consumed_preview = true;
        }
        if (event.button.button == SDL_BUTTON_LEFT) {
            left_held.store(false, std::memory_order_relaxed);
            repeat_press.store(0, std::memory_order_relaxed);
            ClearSliderDrag();
            return (ours || consumed_preview) ? 1 : 0;
        }
        return (ours || consumed_preview) ? 1 : 0;
    }
    if (!ours) {
        return 0;
    }
    if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
        SetPointer(window, event.button.x, event.button.y);
        const float px = pointer_x.load(std::memory_order_relaxed);
        const float py = pointer_y.load(std::memory_order_relaxed);
        const bool chrmake_live = BbPortraitRemaster::IsChrMakePreviewActive();
        const bool in_preview = InChrMakePreviewArea(px, py);

        // Character Creation 3D preview clean PC-native mouse controls:
        //   - LMB drag on preview: direct 1:1 orbit (CSMenuAsmModelRend::Rotate)
        //   - MMB drag anywhere: pan camera orbit center / pivot (CSMenuAsmModelRend::target +0x808)
        //   - MMB click (no drag): reset camera & pivot (CSMenuAsmModelRend::ResetCamera, native R3)
        //   - Wheel up/down on preview: instant 0-latency zoom in/out (CSMenuAsmModelRend::Zoom)
        //   - RMB click anywhere: ALWAYS Return / Back (consistent across every menu in the game)
        if (chrmake_live && event.button.button == SDL_BUTTON_MIDDLE) {
            preview_drag_dist.store(0.0f, std::memory_order_relaxed);
            preview_drag_btn.store(SDL_BUTTON_MIDDLE, std::memory_order_relaxed);
            preview_drag_active.store(true, std::memory_order_relaxed);
            return 1;
        }
        if (in_preview && event.button.button == SDL_BUTTON_LEFT) {
            preview_drag_dist.store(0.0f, std::memory_order_relaxed);
            preview_drag_btn.store(SDL_BUTTON_LEFT, std::memory_order_relaxed);
            preview_drag_active.store(true, std::memory_order_relaxed);
            return 1;
        }

        if (event.button.button == SDL_BUTTON_LEFT) {
            left_held.store(true, std::memory_order_relaxed);
            click_ms.store(NowMs(), std::memory_order_relaxed);
            click.store(true, std::memory_order_relaxed);
        } else if (event.button.button == SDL_BUTTON_RIGHT) {
            wheel_steps.store(0, std::memory_order_relaxed);
            presses.fetch_or(BackButton(), std::memory_order_relaxed);
        }
        return 1;
    }
    if (event.type == SDL_EVENT_MOUSE_WHEEL) {
        const float notches =
            event.wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -event.wheel.y : event.wheel.y;
        if (notches != 0.0f) {
            const float px = pointer_x.load(std::memory_order_relaxed);
            const float py = pointer_y.load(std::memory_order_relaxed);
            if (InChrMakePreviewArea(px, py)) {
                BbPortraitRemaster::AddChrMakeMouseZoomNotches(notches);
                return 1;
            }
            const int step = notches > 0.0f ? 1 : -1;
            const int cur = wheel_steps.load(std::memory_order_relaxed);
            const int next = (cur != 0 && (cur > 0) != (step > 0)) ? step : std::clamp(cur + step, -6, 6);
            wheel_steps.store(next, std::memory_order_relaxed);
            wheel_or_nav_ms.store(NowMs(), std::memory_order_relaxed);
            nav_anchor_x.store(px, std::memory_order_relaxed);
            nav_anchor_y.store(py, std::memory_order_relaxed);
            nav_hover_locked.store(true, std::memory_order_relaxed);
        }
        return 1;
    }
    return 0;
}

/// BB_MENU_POINTER_FILE=<file> (tests): "x y [click|right|up|down]" in stage pixels, applied
/// when the file changes, as the mouse would.
void ReadTestFile() {
    static const char* path = std::getenv("BB_MENU_POINTER_FILE");
    static std::int64_t next_ms = 0;
    static char last[128] = {};
    const std::int64_t now = NowMs();
    if (!path || now < next_ms) {
        return;
    }
    next_ms = now + 200;
    char text[128] = {};
    if (FILE* f = std::fopen(path, "r")) {
        const std::size_t n = std::fread(text, 1, sizeof(text) - 1, f);
        text[n] = 0;
        std::fclose(f);
    }
    if (!text[0] || std::strcmp(text, last) == 0) {
        return;
    }
    std::memcpy(last, text, sizeof(last));
    float x = 0.0f, y = 0.0f;
    char action[16] = {};
    if (std::sscanf(text, "%f %f %15s", &x, &y, action) < 2) {
        return;
    }
    pointer_x.store(x, std::memory_order_relaxed);
    pointer_y.store(y, std::memory_order_relaxed);
    pointer_in.store(true, std::memory_order_relaxed);
    if (!std::strcmp(action, "click")) {
        click_ms.store(now, std::memory_order_relaxed);
        click.store(true, std::memory_order_relaxed);
    } else if (!std::strcmp(action, "right")) {
        presses.fetch_or(BackButton(), std::memory_order_relaxed);
    } else if (!std::strcmp(action, "up") || !std::strcmp(action, "down")) {
        presses.fetch_or(action[0] == 'u' ? Up : Down, std::memory_order_relaxed);
    }
    std::printf("Menu pointer: test %.0f %.0f %s (in a menu: %d)\n", x, y, action, InMenu() ? 1 : 0);
}

/// The pad state the game reads (pad thread): the pointer's presses, each held long enough for
/// the game to see it, with a gap after.
void OnPad(std::uint32_t* buttons, std::uint8_t* /*sticks*/) {
    // Only D-pad buttons steer Bloodborne's Scaleform menu lists. Left Stick (WASD on keyboard)
    // is character locomotion in in-game menus (Inventory/Equipment/Lamp CommandList) and does
    // NOT navigate those lists — treating Left Stick as `pad_steering` froze mouse hover across
    // every menu whenever W/A/S/D was held. Menus that DO react to Left Stick (Title/Options)
    // are still micro-jitter guarded automatically via external cursor-change detection in
    // `OnListUpdate` / `OnComponentSelectorUpdate`.
    const bool raw_steering = (*buttons & (Up | Right | Down | Left)) != 0;
    ReadTestFile();
    static std::uint32_t holding = 0;
    static std::int64_t until_ms = 0, repeat_ms = 0;
    const std::int64_t now = NowMs();
    if (!InMenu() || BbOverlay::CapturesInput() || BbGameMenu::CapturesInput() ||
        BbGameMenu::InCaptureCooldown()) {
        if (BbGameMenu::InCaptureCooldown()) {
            *buttons = 0;
            click.store(false, std::memory_order_relaxed);
        }
        presses.store(0, std::memory_order_relaxed);
        wheel_steps.store(0, std::memory_order_relaxed);
        repeat_press.store(0, std::memory_order_relaxed);
        pad_steering.store(false, std::memory_order_relaxed);
        preview_drag_active.store(false, std::memory_order_relaxed);
        preview_drag_dist.store(0.0f, std::memory_order_relaxed);
        ClearSliderDrag();
        BbPortraitRemaster::ClearChrMakeMouseInput();
        holding = 0;
        return;
    }
    if (!BbPortraitRemaster::IsChrMakePreviewActive()) {
        preview_drag_active.store(false, std::memory_order_relaxed);
        preview_drag_dist.store(0.0f, std::memory_order_relaxed);
        BbPortraitRemaster::ClearChrMakeMouseInput();
    }
    constexpr std::int64_t PressMs = 45, GapMs = 35, RepeatDelayMs = 400, RepeatMs = 120;
    if (holding && now >= until_ms) {
        holding = 0;
        until_ms = now + GapMs;
    }
    if (!holding && now >= until_ms) {
        if (const std::uint32_t next = presses.exchange(0, std::memory_order_relaxed)) {
            holding = next;
            until_ms = now + PressMs;
            repeat_ms = now + RepeatDelayMs;
        } else if (const int w =
                       (BbGameMenu::DirectWheelScrollActive() ||
                        now - direct_list_wheel_ms.load(std::memory_order_relaxed) < 150)
                           ? 0
                           : wheel_steps.load(std::memory_order_relaxed);
                   w != 0) {
            wheel_steps.store(w > 0 ? w - 1 : w + 1, std::memory_order_relaxed);
            holding = w > 0 ? Up : Down;
            until_ms = now + PressMs;
            repeat_ms = now + RepeatDelayMs;
        } else if (const std::uint32_t arrow = repeat_press.load(std::memory_order_relaxed);
                   arrow && left_held.load(std::memory_order_relaxed) && now >= repeat_ms) {
            holding = arrow;
            until_ms = now + PressMs;
            repeat_ms = now + RepeatMs;
        }
    }
    *buttons |= holding;
    const bool active_nav = raw_steering || (holding & (Up | Right | Down | Left)) != 0 ||
                            wheel_steps.load(std::memory_order_relaxed) != 0;
    pad_steering.store(active_nav, std::memory_order_relaxed);
    if (active_nav) {
        wheel_or_nav_ms.store(now, std::memory_order_relaxed);
        nav_anchor_x.store(pointer_x.load(std::memory_order_relaxed), std::memory_order_relaxed);
        nav_anchor_y.store(pointer_y.load(std::memory_order_relaxed), std::memory_order_relaxed);
        nav_hover_locked.store(true, std::memory_order_relaxed);
    }
}

} // namespace

void Install() {
    // BB_MENU_POINTER=0: off.
    if (const char* setting = std::getenv("BB_MENU_POINTER"); setting && setting[0] == '0') {
        return;
    }
    if (!Core::InstallGuestCodeHook(reinterpret_cast<void*>(At(ListUpdate)), ListUpdateEntry, 0,
                                    OnListUpdate)) {
        std::printf("Menu pointer: the game's list update differs (another build): off\n");
        return;
    }
    const bool slider_ok = Core::InstallGuestCodeHook(reinterpret_cast<void*>(At(SliderUpdate)),
                                                      SliderUpdateEntry, 0, OnSliderUpdate);
    const bool panel_ok = Core::InstallGuestCodeHook(
        reinterpret_cast<void*>(At(SelectorPanelUpdate)), SelectorPanelUpdateEntry, 0,
        OnComponentSelectorUpdate);
    slider_hook_installed.store(slider_ok, std::memory_order_relaxed);
    bbgpu_add_event_filter(OnEvent);
    bbgpu_add_pointer_query(PointerWanted);
    bbgpu_add_pad_filter(OnPad);
    std::printf("Menu pointer: on (lists=1, sliders=%d, panels=%d)\n", slider_ok ? 1 : 0,
                panel_ok ? 1 : 0);
}

int PostHoverCursor(const void* list, int fallback) {
    if (list && last_updated_list.load(std::memory_order_relaxed) == list) {
        const int idx = last_post_hover_cursor.load(std::memory_order_relaxed);
        if (idx >= 0) {
            return idx;
        }
    }
    return fallback;
}

float PointerX() {
    return pointer_x.load(std::memory_order_relaxed);
}

float PointerY() {
    return pointer_y.load(std::memory_order_relaxed);
}

bool PointerActive() {
    return pointer_in.load(std::memory_order_relaxed) && bbgpu_menu_cursor_active() != 0;
}

bool LeftMouseHeld() {
    return left_held.load(std::memory_order_relaxed);
}

bool ConsumePendingClick() {
    return click.exchange(false, std::memory_order_relaxed);
}

int TakeWheelSteps() {
    return wheel_steps.exchange(0, std::memory_order_relaxed);
}

void NoteMenuActive() {
    list_focus_ms.store(NowMs(), std::memory_order_relaxed);
}

void LockHoverAtCurrentPointer() {
    wheel_or_nav_ms.store(NowMs(), std::memory_order_relaxed);
    nav_anchor_x.store(pointer_x.load(std::memory_order_relaxed), std::memory_order_relaxed);
    nav_anchor_y.store(pointer_y.load(std::memory_order_relaxed), std::memory_order_relaxed);
    nav_hover_locked.store(true, std::memory_order_relaxed);
}

bool MoveListCursor(void* list_component, int target_index) {
    if (!list_component) {
        return false;
    }
    auto* comp = static_cast<std::uint8_t*>(list_component);
    const int count = Field<std::int32_t>(comp, Count);
    if (count <= 0) {
        return false;
    }
    const int clamped = std::clamp(target_index, 0, count - 1);
    const int line_scroll = Field<std::int32_t>(comp, Scroll);
    const int lines = std::max(1, Field<std::int32_t>(comp, Lines));
    const int rel = std::clamp(clamped - line_scroll, 0, lines - 1);
    List list{comp};
    const bool ok = list.MoveTo(clamped, std::uint64_t(std::uint32_t(rel)) << 32);
    last_updated_list.store(comp, std::memory_order_relaxed);
    last_post_hover_cursor.store(list.CursorIndex(), std::memory_order_relaxed);
    return ok;
}

int StepCustomOptionSlider(void* slider_key, const void* root_mc, const void* bar_mc,
                           const void* left_mc, const void* right_mc, int cur_val, int min_val,
                           int max_val, bool is_focused, int step) {
    if (!slider_key || !At(0) || max_val <= min_val) {
        return -1;
    }
    auto* key = static_cast<std::uint8_t*>(slider_key);
    const bool dragging_me = (slider_drag_comp.load(std::memory_order_relaxed) == key);
    const bool arrow_me = (slider_arrow_comp.load(std::memory_order_relaxed) == key);
    if (!is_focused && !dragging_me && !arrow_me) {
        return -1;
    }
    if (BbOverlay::CapturesInput() || BbGameMenu::CapturesInput() ||
        BbGameMenu::InCaptureCooldown()) {
        if (dragging_me) {
            ClearSliderDrag();
        }
        return -1;
    }
    if (!left_held.load(std::memory_order_relaxed)) {
        if (dragging_me) {
            ClearSliderDrag();
        }
        if (arrow_me) {
            slider_arrow_comp.store(nullptr, std::memory_order_relaxed);
            slider_arrow_dir.store(0, std::memory_order_relaxed);
        }
    }
    if (!pointer_in.load(std::memory_order_relaxed) || !bbgpu_menu_cursor_active()) {
        return -1;
    }

    SliderGeometry g{};
    if (!ComputeSliderGeometryFromObjects(
            Value::DisplayObjectAt(reinterpret_cast<Addr>(root_mc)),
            Value::DisplayObjectAt(reinterpret_cast<Addr>(bar_mc)),
            Value::DisplayObjectAt(reinterpret_cast<Addr>(left_mc)),
            Value::DisplayObjectAt(reinterpret_cast<Addr>(right_mc)), g)) {
        return -1;
    }

    const float x = pointer_x.load(std::memory_order_relaxed);
    const float y = pointer_y.load(std::memory_order_relaxed);
    const std::int64_t now = NowMs();
    const bool over_slider = x >= g.hit_rect.x1 && x <= g.hit_rect.x2 && y >= g.hit_rect.y1 &&
                             y <= g.hit_rect.y2;
    if (over_slider) {
        last_item_hover_ms.store(now, std::memory_order_relaxed);
    }

    const int step_size = std::max(1, step);
    auto value_from_x = [&](float px, float x1, float x2) {
        const float span = std::max(x2 - x1, 1.0f);
        const float t = std::clamp((px - x1) / span, 0.0f, 1.0f);
        const int steps = static_cast<int>(std::lround(t * float(max_val - min_val) / float(step_size)));
        return std::clamp(min_val + steps * step_size, min_val, max_val);
    };

    // Active sticky drag: track mouse X 1:1 even if the cursor drifts vertically or past 0%/100%.
    if (slider_drag_comp.load(std::memory_order_relaxed) == key &&
        left_held.load(std::memory_order_relaxed)) {
        click.store(false, std::memory_order_relaxed);
        slider_drag_seen_ms.store(now, std::memory_order_relaxed);
        slider_drag_x1 = g.track_x1;
        slider_drag_x2 = g.track_x2;
        last_item_hover_ms.store(now, std::memory_order_relaxed);
        return value_from_x(x, slider_drag_x1, slider_drag_x2);
    }

    // Active arrow hold-repeat: holding LMB on `<` or `>` steps smoothly.
    if (slider_arrow_comp.load(std::memory_order_relaxed) == key &&
        slider_arrow_dir.load(std::memory_order_relaxed) != 0 &&
        left_held.load(std::memory_order_relaxed)) {
        if (now >= slider_arrow_next_ms.load(std::memory_order_relaxed)) {
            slider_arrow_next_ms.store(now + 50, std::memory_order_relaxed);
            return std::clamp(cur_val + slider_arrow_dir.load(std::memory_order_relaxed) * step_size,
                              min_val, max_val);
        }
        return -1;
    }

    const bool clicked = TakeClick();
    if (!clicked || !over_slider) {
        return -1;
    }

    const bool on_left = g.has_left_arrow && x >= g.left_arrow.x1 - 12.0f &&
                         x <= g.left_arrow.x2 + 2.0f && y >= g.left_arrow.y1 - 8.0f &&
                         y <= g.left_arrow.y2 + 8.0f;
    const bool on_right = g.has_right_arrow && x >= g.right_arrow.x1 - 2.0f &&
                          x <= g.right_arrow.x2 + 12.0f && y >= g.right_arrow.y1 - 8.0f &&
                          y <= g.right_arrow.y2 + 8.0f;
    if (on_left || on_right) {
        if (!click.exchange(false, std::memory_order_relaxed)) {
            return -1;
        }
        nav_hover_locked.store(false, std::memory_order_relaxed);
        const int dir = on_left ? -1 : 1;
        slider_arrow_comp.store(key, std::memory_order_relaxed);
        slider_arrow_dir.store(dir, std::memory_order_relaxed);
        slider_arrow_next_ms.store(now + 320, std::memory_order_relaxed);
        return std::clamp(cur_val + dir * step_size, min_val, max_val);
    }

    if (x >= g.grab_x1 - 4.0f && x <= g.grab_x2 + 4.0f) {
        if (!click.exchange(false, std::memory_order_relaxed)) {
            return -1;
        }
        nav_hover_locked.store(false, std::memory_order_relaxed);
        slider_drag_x1 = g.track_x1;
        slider_drag_x2 = g.track_x2;
        slider_drag_comp.store(key, std::memory_order_relaxed);
        slider_drag_seen_ms.store(now, std::memory_order_relaxed);
        return value_from_x(x, slider_drag_x1, slider_drag_x2);
    }
    return -1;
}

void HandleSelectPopupOutsideClick(const void* row_key, void* list_component) {
    if (!row_key || !list_component || !At(0)) {
        return;
    }
    const std::int64_t now = NowMs();
    static const void* tracked_row = nullptr;
    static std::int64_t opened_ms = 0;
    static std::int64_t last_seen_ms = 0;
    if (row_key != tracked_row || (now - last_seen_ms) > 150) {
        tracked_row = row_key;
        opened_ms = now;
        last_seen_ms = now;
        return;
    }
    last_seen_ms = now;

    if (!pointer_in.load(std::memory_order_relaxed) || !bbgpu_menu_cursor_active() ||
        BbOverlay::CapturesInput() || BbGameMenu::CapturesInput() || IsSliderDragActive()) {
        return;
    }
    auto* comp = static_cast<std::uint8_t*>(list_component);
    if (active_sb_drag_list.load(std::memory_order_relaxed) == comp) {
        return;
    }
    if (!TakeClick()) {
        return;
    }
    // Never dismiss from the click that opened the pop-up.
    if (click_ms.load(std::memory_order_relaxed) <= opened_ms + 30) {
        return;
    }

    List list{comp};
    const int count = Field<std::int32_t>(comp, Count);
    const int lines = std::max(1, Field<std::int32_t>(comp, Lines));
    const int vis_rows = std::clamp(count > 0 ? std::min(count, lines) : lines, 1, 16);

    Rect box{1e9f, 1e9f, -1e9f, -1e9f};
    const bool have_box = list.VisibleItemsBounds(vis_rows, box);
    if (have_box) {
        // Account for the gothic pop-up frame border + top/bottom scroll arrow strips.
        box.x1 -= 28.0f;
        box.x2 += 28.0f;
        box.y1 -= 46.0f;
        box.y2 += 46.0f;
        Value sb;
        if (count > lines && list.MakeScrollBar(sb)) {
            Rect sb_rect{};
            if (ScrollBarTrackRect(sb, sb.DisplayObject(), sb_rect)) {
                box.x1 = std::min(box.x1, sb_rect.x1 - 12.0f);
                box.x2 = std::max(box.x2, sb_rect.x2 + 18.0f);
                box.y1 = std::min(box.y1, sb_rect.y1 - 16.0f);
                box.y2 = std::max(box.y2, sb_rect.y2 + 16.0f);
            }
        }
    } else {
        const Addr root = list.Root();
        if (!root || !Shown(root) || !StageBounds(root, box)) {
            return;
        }
        box.x1 -= 8.0f;
        box.x2 += 8.0f;
        box.y1 -= 8.0f;
        box.y2 += 8.0f;
    }

    const float x = pointer_x.load(std::memory_order_relaxed);
    const float y = pointer_y.load(std::memory_order_relaxed);
    const bool inside = (x >= box.x1 && x <= box.x2 && y >= box.y1 && y <= box.y2);
    if (!inside && click.exchange(false, std::memory_order_relaxed)) {
        nav_hover_locked.store(false, std::memory_order_relaxed);
        presses.fetch_or(BackButton(), std::memory_order_relaxed);
    }
}

} // namespace BbMenuPointer
