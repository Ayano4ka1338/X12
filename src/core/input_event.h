#ifndef X12_INPUT_EVENT_H
#define X12_INPUT_EVENT_H
#include <stdbool.h>
#include <stdint.h>

enum x12_input_kind {
    X12_POINTER_MOTION,
    X12_POINTER_ENTER,
    X12_POINTER_LEAVE,
    X12_POINTER_BUTTON,
    X12_POINTER_SCROLL,
    X12_KEYBOARD_KEY,
};

struct x12_input_event {
    enum x12_input_kind kind;
    uint32_t time, code;
    uint32_t modifiers;
    uint32_t crossing_child;
    uint8_t crossing_detail;
    bool pressed, repeat;
    bool forwarded;
    double root_x, root_y;
    unsigned buttons;
};
#endif
