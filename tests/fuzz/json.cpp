// What the language model answers
#include "app/json.h"
static size_t walk(const Json &j) { size_t n = j.text.size() + j.key.size(); for (const Json &i : j.items) n += walk(i); return n + (j.get("content") != nullptr); }
extern "C" int fuzz_one(const uint8_t *d, size_t n) {
    std::string own(reinterpret_cast<const char *>(d), n);
    Json j;
    if (read_json(own, j)) { volatile size_t kept = walk(j); (void)kept; Json again; if (j.kind == Json::STRING && (!read_json(json_quoted(j.text), again) || again.text != j.text)) __builtin_trap(); }
    return 0;
}
