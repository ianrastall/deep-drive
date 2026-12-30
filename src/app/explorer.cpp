#include "explorer.h"
#include "text.h"

#include <algorithm>

namespace {
class Key {
public:
    Key(const std::wstring &path, bool write, bool create = false) {
        const REGSAM how = write ? KEY_READ | KEY_WRITE : KEY_READ;
        if (create) RegCreateKeyExW(HKEY_CURRENT_USER, path.c_str(), 0, nullptr, 0, how, nullptr, &k_, nullptr);
        else RegOpenKeyExW(HKEY_CURRENT_USER, path.c_str(), 0, how, &k_);
    }
    ~Key() { if (k_) RegCloseKey(k_); }
    Key(const Key &) = delete;
    Key &operator=(const Key &) = delete;
    explicit operator bool() const { return k_ != nullptr; }

    bool get(const std::wstring &name, DWORD &type, std::vector<BYTE> &data) const {
        DWORD n = 0;
        if (!k_ || RegQueryValueExW(k_, name.c_str(), nullptr, &type, nullptr, &n) != ERROR_SUCCESS) return false;
        data.resize(n);
        if (RegQueryValueExW(k_, name.c_str(), nullptr, &type, data.data(), &n) != ERROR_SUCCESS) return false;
        data.resize(n);
        return true;
    }
    bool text(const std::wstring &name, std::wstring &out) const {
        DWORD type;
        std::vector<BYTE> d;
        if (!get(name, type, d) || (type != REG_SZ && type != REG_EXPAND_SZ)) return false;
        out.assign(reinterpret_cast<const wchar_t *>(d.data()), d.size() / sizeof(wchar_t));
        while (!out.empty() && out.back() == 0) out.pop_back();
        return true;
    }
    bool set(const std::wstring &name, DWORD type, const void *data, size_t bytes) {
        return k_ && RegSetValueExW(k_, name.c_str(), 0, type, static_cast<const BYTE *>(data), static_cast<DWORD>(bytes)) == ERROR_SUCCESS;
    }
    bool set(const std::wstring &name, const std::wstring &v) { return set(name, REG_SZ, v.c_str(), (v.size() + 1) * sizeof(wchar_t)); }
    void remove(const std::wstring &name) { if (k_) RegDeleteValueW(k_, name.c_str()); }
    bool empty() const {
        DWORD keys = 1, values = 1;
        return k_ && RegQueryInfoKeyW(k_, nullptr, nullptr, nullptr, &keys, nullptr, nullptr, &values, nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS &&
               keys == 0 && values == 0;
    }
private:
    HKEY k_ = nullptr;
};
}

static std::wstring above(const std::wstring &key) { return key.substr(0, key.rfind(L'\\')); }

ExplorerSwitch::ExplorerSwitch(std::wstring program, std::wstring classes, std::wstring notes)
    : program_(std::move(program)), classes_(std::move(classes)), notes_(std::move(notes)) {}

std::vector<ExplorerSwitch::Entry> ExplorerSwitch::entries() const {
    std::vector<Entry> e;
    const std::wstring exe = L"\"" + program_ + L"\"", none;
    // Real folders and drives only. Control Panel, archives and the like stay with Explorer.
    for (const wchar_t *what : {L"\\Directory\\shell", L"\\Drive\\shell"}) {
        const std::wstring shell = classes_ + what;
        for (const wchar_t *verb : {L"\\open\\command", L"\\explore\\command"}) {
            e.push_back({shell + verb, L"", exe + L" \"%1\""});
            e.push_back({shell + verb, L"DelegateExecute", none});     // or Explorer's own would count
        }
        e.push_back({shell, L"", L"open"});
    }
    // Win+E
    const std::wstring win_e = classes_ + L"\\CLSID\\{52205fd8-5dfb-447d-801a-d0b52f2e83e1}\\shell\\opennewwindow\\command";
    e.push_back({win_e, L"", exe});
    e.push_back({win_e, L"DelegateExecute", none});
    return e;
}

bool ExplorerSwitch::is_on() const {
    const Entry e = entries()[0];
    std::wstring now;
    return Key(e.key, false).text(e.name, now) && same_text(now, e.value);
}

// ---- Undo file -------------------------------------------------------------

static std::wstring reg_name(const std::wstring &name) { return name.empty() ? L"@" : L"\"" + name + L"\""; }

static std::wstring reg_hex(DWORD type, const std::vector<BYTE> &data) {
    std::wstring s = L"hex(" + std::to_wstring(type) + L"):";
    wchar_t two[8];
    for (size_t i = 0; i < data.size(); ++i) {
        swprintf(two, 8, i ? L",%02x" : L"%02x", data[i]);
        s += two;
    }
    return s;
}

static bool write_file(const std::wstring &path, const std::wstring &text) {
    Handle f(CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
    DWORD n = 0;
    const DWORD bytes = static_cast<DWORD>(text.size() * sizeof(wchar_t));
    return f && WriteFile(f.get(), text.data(), bytes, &n, nullptr) && n == bytes;
}

// ---- On and off ------------------------------------------------------------

// The notes hold, for entry n: "n" = the value it had, if any, and "keys" = the keys made for this.
bool ExplorerSwitch::turn_on(const std::wstring &undo_file) {
    const std::vector<Entry> all = entries();
    if (is_on() && Key(notes_, false)) return true;
    if (Key(notes_, false)) turn_off();        // left by a copy of this program elsewhere

    std::vector<std::wstring> made;
    std::wstring undo = L"\xFEFFWindows Registry Editor Version 5.00\r\n\r\n";
    std::wstring last;
    {
        Key notes(notes_, true, true);
        if (!notes) return false;
        for (size_t i = 0; i < all.size(); ++i) {
            const Entry &e = all[i];
            for (std::wstring k = e.key; k.size() > classes_.size(); k = above(k)) {
                if (!Key(k, false) && std::find(made.begin(), made.end(), k) == made.end()) made.push_back(k);
            }
            DWORD type = 0;
            std::vector<BYTE> data;
            std::wstring now;
            const Key before(e.key, false);
            // Should the notes of an earlier time be lost, this is not a value to go back to.
            const bool ours = before.text(e.name, now) && !e.value.empty() && same_text(now, e.value) && e.value != L"open";
            const bool had = !ours && before.get(e.name, type, data);
            if (had && !notes.set(std::to_wstring(i), type, data.data(), data.size())) return false;
            if (e.key != last) undo += L"[HKEY_CURRENT_USER\\" + e.key + L"]\r\n";
            last = e.key;
            undo += reg_name(e.name) + L"=" + (had ? reg_hex(type, data) : std::wstring(L"-")) + L"\r\n";
        }
        // Longest first, so that each is empty by the time it goes.
        std::sort(made.begin(), made.end(), [](const std::wstring &a, const std::wstring &b) { return a.size() > b.size(); });
        std::wstring keys;
        undo += L"\r\n";
        for (const std::wstring &k : made) {
            keys += k + L"\n";
            // Not the shared ones above them: others may have put something there by then.
            if (k.find(L"\\shell\\") != std::wstring::npos) undo += L"[-HKEY_CURRENT_USER\\" + k + L"]\r\n";
        }
        undo += L"[-HKEY_CURRENT_USER\\" + notes_ + L"]\r\n";
        if (!notes.set(L"keys", keys) || !notes.set(L"program", program_)) return false;
    }
    if (!write_file(undo_file, undo)) {
        RegDeleteTreeW(HKEY_CURRENT_USER, notes_.c_str());
        return false;
    }
    for (const Entry &e : all) {
        if (!Key(e.key, true, true).set(e.name, e.value)) {
            turn_off();
            return false;
        }
    }
    return true;
}

std::wstring ExplorerSwitch::owner() const {
    std::wstring program;
    Key(notes_, false).text(L"program", program);
    return program;
}

void ExplorerSwitch::let_go() {
    const std::vector<Entry> all = entries();
    for (const Entry &e : all) {
        // The other values only mean something beside a command that is ours.
        std::wstring now;
        const std::wstring command = e.value == L"open" ? e.key + L"\\open\\command" : e.key;
        if (!Key(command, false).text(L"", now) || now.find(program_) == std::wstring::npos) continue;
        if (e.name.empty() && e.value != L"open") continue;                    // last
        Key(e.key, true).remove(e.name);
    }
    for (const Entry &e : all) {
        std::wstring now;
        if (e.name.empty() && e.value != L"open" && Key(e.key, false).text(L"", now) && same_text(now, e.value)) Key(e.key, true).remove(L"");
    }
    for (const Entry &e : all) {
        for (std::wstring k = e.key; k.size() > classes_.size() && Key(k, false).empty(); k = above(k)) RegDeleteKeyW(HKEY_CURRENT_USER, k.c_str());
    }
}

bool ExplorerSwitch::turn_off() {
    std::wstring keys, program;
    {
        Key notes(notes_, false);
        if (!notes) return !is_on();
        notes.text(L"keys", keys);
        notes.text(L"program", program);
        const std::vector<Entry> all = ExplorerSwitch(program, classes_, notes_).entries();
        for (size_t i = 0; i < all.size(); ++i) {
            Key k(all[i].key, true);
            std::wstring now;
            // Something set by another program since then stays.
            if (!k || !k.text(all[i].name, now) || !same_text(now, all[i].value)) continue;
            DWORD type = 0;
            std::vector<BYTE> data;
            if (notes.get(std::to_wstring(i), type, data)) k.set(all[i].name, type, data.data(), data.size());
            else k.remove(all[i].name);
        }
    }
    for (size_t a = 0, b; (b = keys.find(L'\n', a)) != std::wstring::npos; a = b + 1) {
        const std::wstring k = keys.substr(a, b - a);
        if (Key(k, false).empty()) RegDeleteKeyW(HKEY_CURRENT_USER, k.c_str());
    }
    RegDeleteTreeW(HKEY_CURRENT_USER, notes_.c_str());
    // The key above the notes, if nothing else is in it
    if (const std::wstring up = above(notes_); Key(up, false).empty()) RegDeleteKeyW(HKEY_CURRENT_USER, up.c_str());
    return !is_on();
}
