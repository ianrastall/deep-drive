// Just enough JSON to talk to the model helper. Text is UTF-8.
#pragma once
#include "base.h"

struct Json {
    enum Kind { NOTHING, BOOLEAN, NUMBER, STRING, ARRAY, OBJECT } kind = NOTHING;
    std::string text;                          // of a string; of a number or boolean, as it was written
    std::string key;                           // if it is inside an object
    std::vector<Json> items;

    const Json *get(std::string_view name) const;          // null if absent
};
// False if it is not JSON from start to end, or nested too deeply.
bool read_json(std::string_view text, Json &out);

std::string json_quoted(std::string_view text);
