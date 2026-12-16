// SPDX-License-Identifier: Apache-2.0
#include "../user/x11/xwm.h"
#include <cassert>
#include <cstring>
#include <map>
#include <string>
#include <vector>

using Packet = std::vector<uint8_t>;
constexpr uint32_t root = 1, editor = 0x400110, other = 0x400111, popup = 0x400112;
constexpr uint32_t receiver = 0x800011, control = 0xfedcba98, chinese = 0x00adb8e4;
constexpr const char *ime = "_XJ380_IME_V1";

static void put(Packet &packet, size_t offset, uint32_t value, size_t size = 4)
{
    memcpy(packet.data() + offset, &value, size);
}

static uint32_t get(const Packet &packet, size_t offset)
{
    uint32_t value;
    memcpy(&value, packet.data() + offset, sizeof(value));
    return value;
}

struct Display
{
    struct Update
    {
        uint32_t surface, control;
        int32_t x, y;
    };
    std::vector<Packet> requests;
    std::vector<Update> updates;
    std::map<std::string, uint32_t> atoms;
    size_t next = 1; // X11 setup does not consume a request serial.
    xjx11::Manager *manager;

    static bool emit(void *context, const void *data, size_t size)
    {
        auto *bytes = static_cast<const uint8_t *>(data);
        static_cast<Display *>(context)->requests.emplace_back(bytes, bytes + size);
        return true;
    }

    static void update(void *context, uint32_t surface, uint32_t field, int32_t x, int32_t y)
    {
        static_cast<Display *>(context)->updates.push_back({surface, field, x, y});
    }

    // Answer setup, atom, extension, property and barrier requests. All other
    // packets are captured verbatim so assertions check the wire format.
    void feed(const Packet &packet)
    {
        assert(xjx11::feed(manager, packet.data(), packet.size()));
        while (next < requests.size())
        {
            Packet request = requests[next], reply(32);
            reply[0] = 1;
            put(reply, 2, next++, 2);
            if (request[0] == 16)
            {
                std::string name(reinterpret_cast<const char *>(request.data() + 8), get(request, 4) & 0xffff);
                atoms[name] = 100 + next;
                put(reply, 8, atoms[name]);
            }
            else if (request[0] == 98) { reply[8] = 1; reply[9] = 150; }
            else if (request[0] != 20 && request[0] != 43) continue;
            assert(xjx11::feed(manager, reply.data(), reply.size()));
        }
    }

    explicit Display(bool enable)
    {
        auto window = [](void *, uint32_t, const char *, bool, bool) { return true; };
        auto action = [](void *, uint32_t, xjx11::WindowAction, xjx11::WindowState &state) {
            state = {640, 480, false, false};
            return true;
        };
        manager = xjx11::create({this, emit, window, action, nullptr, nullptr});
        assert(manager && !xjx11::enable_text_input(manager, nullptr));
        if (enable) assert(xjx11::enable_text_input(manager, update));
        Packet setup(80);
        setup[0] = 1; setup[28] = 1;
        put(setup, 6, 18, 2);
        put(setup, 12, 0x10000); put(setup, 16, 0xffff); put(setup, 40, root);
        feed(setup);
        assert(xjx11::ready(manager) && !xjx11::enable_text_input(manager, update));
        assert(atoms.count(ime) == unsigned(enable));
    }

    ~Display() { xjx11::destroy(manager); }

    void notify(uint8_t kind, uint32_t id, bool redirect = false)
    {
        Packet event(32);
        event[0] = kind;
        put(event, 4, root); put(event, 8, id);
        event[kind == 16 ? 22 : 12] = redirect;
        feed(event);
    }

    void message(uint32_t id, const char *name, uint32_t first, uint32_t second = 0, uint32_t enabled = 0,
                 uint8_t format = 32)
    {
        Packet event(32);
        event[0] = 33 | 128; event[1] = format;
        put(event, 4, id); put(event, 8, atoms.at(name));
        put(event, 12, first); put(event, 16, second);
        put(event, 20, -7); put(event, 24, 123); put(event, 28, enabled);
        feed(event);
    }

    void map(uint32_t id, uint32_t surface, bool redirect = false)
    {
        notify(16, id, redirect);
        notify(19, id, redirect);
        message(id, "WL_SURFACE_ID", surface);
    }

    void dropped(uint32_t surface = 21, uint32_t field = control, uint32_t text = chinese)
    {
        size_t count = requests.size();
        assert(xjx11::commit_text(manager, surface, field, text));
        assert(requests.size() == count && xjx11::ready(manager));
    }

    void check_commit(uint32_t reply, uint32_t text)
    {
        size_t count = requests.size();
        assert(xjx11::commit_text(manager, 21, control, text) && requests.size() == count + 1);
        const Packet &packet = requests.back();
        assert(packet.size() == 44 && packet[0] == 25 && !packet[1] && packet[2] == 11 && !packet[3]);
        assert(get(packet, 4) == reply && !get(packet, 8));
        assert(packet[12] == 33 && packet[13] == 32 && get(packet, 16) == reply && get(packet, 20) == atoms.at(ime));
        assert(get(packet, 24) == editor && get(packet, 28) == control && get(packet, 32) == text);
        assert(!get(packet, 36) && !get(packet, 40));
    }
};

int main()
{
    Display disabled(false);
    disabled.dropped();
    Display d(true);
    d.map(editor, 21);
    d.map(other, 22);
    d.map(popup, 23, true);
    d.notify(16, receiver);
    d.message(editor, ime, receiver, control, 1);
    assert(xjx11::focus(d.manager, 23));
    d.message(popup, ime, receiver, control, 1);
    assert(xjx11::focus(d.manager, 21));
    d.message(other, ime, receiver, control, 1);
    d.message(editor, ime, receiver, 0, 1);
    d.message(editor, ime, receiver, control, 2);
    d.message(editor, ime, receiver, control, 1, 8);
    d.notify(16 | 128, receiver + 1); // A synthetic CreateNotify grants no reply endpoint.
    for (uint32_t id : {0U, root, editor, other, popup, receiver + 1, receiver + 2})
        d.message(editor, ime, id, control, 1);
    assert(d.updates.empty());
    d.dropped();

    // Chromium and GTK can use separate X connections. The reply XID need
    // not share resource ID bits with the active top level.
    d.message(editor, ime, receiver, control, 1);
    d.message(editor, ime, receiver, control, 1);
    assert(d.updates.size() == 2);
    const auto update = d.updates.back();
    assert(update.surface == 21 && update.control == control && update.x == -7 && update.y == 123);
    d.notify(16, receiver + 2);
    d.message(editor, ime, receiver + 2, control, 1);
    d.message(editor, ime, receiver + 2, control, 0);
    d.message(editor, ime, receiver, control + 1, 0);
    d.message(other, ime, receiver, control, 0);
    assert(d.updates.size() == 2);
    d.dropped(22);
    d.dropped(21, control + 1);
    for (uint32_t malformed : {0U, 0xc3U, 0x8041U, 0x80c0U, 0x80a0edU, 0x808090f4U})
        d.dropped(21, control, malformed);
    for (uint32_t scalar : {0x41U, 0xa9c3U, chinese, 0xac929ff0U}) d.check_commit(receiver, scalar);

    d.message(editor, ime, receiver, control, 0);
    assert(d.updates.size() == 3 && !d.updates.back().control && d.updates.back().surface == 21);
    d.message(editor, ime, receiver, control, 1);
    d.dropped();
    d.message(editor, ime, receiver + 2, control, 1);
    assert(xjx11::focus(d.manager, 22));
    assert(d.updates.size() == 5 && !d.updates.back().control);
    assert(xjx11::focus(d.manager, 21));
    d.message(editor, ime, receiver + 2, control, 1);
    d.dropped();

    // Recreate the receiver for every entry into a text field. No lifecycle
    // transition may leave a usable commit target, even after an XID is reused.
    for (unsigned transition = 0; transition < 8; ++transition)
    {
        unsigned reply = receiver + 10 + transition;
        assert(xjx11::focus(d.manager, 21));
        d.notify(16, reply);
        d.message(editor, ime, reply, control, 1);
        d.check_commit(reply, chinese);
        if (transition == 0) assert(xjx11::focus(d.manager, 0));
        if (transition == 1) d.notify(17, reply);
        if (transition == 2) d.notify(19, reply);
        if (transition == 3)
        {
            Packet error(32);
            error[1] = 3; error[10] = 25;
            put(error, 2, d.requests.size() - 1, 2); put(error, 4, reply);
            d.feed(error);
        }
        if (transition == 4) d.message(editor, "WM_CHANGE_STATE", 3);
        if (transition == 5) d.notify(21, reply);
        if (transition == 6) d.notify(18, editor);
        if (transition == 7) d.notify(17, editor);
        assert(!d.updates.back().control && d.updates.back().surface == 21);
        d.dropped();
        if (transition == 6)
        {
            d.notify(19, editor);
            d.message(editor, "WL_SURFACE_ID", 21);
        }
    }
}
