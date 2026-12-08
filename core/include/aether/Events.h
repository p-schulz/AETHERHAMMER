#pragma once
#include <cstdint>

namespace aether {

enum class EventType : uint8_t {
    NoteOn = 1,        // data1 = MIDI note, data2 = velocity (0 is treated as NoteOff)
    NoteOff,           // data1 = MIDI note, data2 = release velocity
    Controller,        // data1 = CC number, data2 = value
    ProgramChange,     // data1 = program
    KeyDownSilent,     // depress a key without the hammer reaching the string (data1 = note)
    AllNotesOff,
};

struct Event {
    uint32_t  frame = 0;   // offset inside the current process() block
    EventType type  = EventType::NoteOn;
    uint8_t   data1 = 0;
    uint8_t   data2 = 0;
};

// Convenience: decode a raw 3-byte MIDI message. Returns false if irrelevant.
inline bool eventFromMidi(const uint8_t* msg, int size, uint32_t frame, Event& out) {
    if (size < 1) return false;
    const uint8_t status = msg[0] & 0xF0;
    const uint8_t d1 = size > 1 ? msg[1] & 0x7F : 0;
    const uint8_t d2 = size > 2 ? msg[2] & 0x7F : 0;
    out.frame = frame;
    out.data1 = d1;
    out.data2 = d2;
    switch (status) {
    case 0x90: out.type = d2 ? EventType::NoteOn : EventType::NoteOff; if (!d2) out.data2 = 64; return true;
    case 0x80: out.type = EventType::NoteOff; return true;
    case 0xB0:
        if (d1 == 120 || d1 == 123) { out.type = EventType::AllNotesOff; return true; }
        out.type = EventType::Controller; return true;
    case 0xC0: out.type = EventType::ProgramChange; return true;
    default: return false;
    }
}

} // namespace aether
