#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <winternl.h>
#include <pdh.h>
#include <sddl.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <climits>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <thread>
#include <tuple>
#include <type_traits>
#include <unordered_map>

#include "app.hpp"
#include "core.hpp"

namespace fs = std::filesystem;

namespace {

std::string narrow(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::wstring env(const wchar_t* name) {
    wchar_t buf[32768];
    DWORD n = GetEnvironmentVariableW(name, buf, 32768);
    return n ? std::wstring(buf, n) : std::wstring{};
}

// A limit from the environment, parsed as strictly as its flag; a value that isn't one is said and the default kept.
uint64_t env_num(const wchar_t* name, uint64_t fallback, uint64_t hi = dm::kMaxQuantity) {
    std::wstring v = env(name);
    if (v.empty()) return fallback;
    auto n = dm::parse_count(narrow(v), 0, hi);
    if (n) return *n;
    std::wcerr << L"[bosun] ignoring " << name << L"=" << v << L": not a whole number up to " << hi << L", so " << fallback << L" applies\n";
    return fallback;
}

uint64_t available_mb() {
    MEMORYSTATUSEX m{};
    m.dwLength = sizeof(m);
    GlobalMemoryStatusEx(&m);
    return m.ullAvailPhys / (1024 * 1024);
}

struct Options {
    // The four limits are resolved in apply_limits (D01 T01 §5): flag, then variable, then config.json, then default.
    int slots = 2;
    uint64_t min_avail_mb = 6144;
    uint64_t max_wait_s = 900;
    std::map<std::string, uint64_t> limit_flags;  // the limits given as flags, by config key
    uint64_t max_write_gb = env_num(L"BOSUN_MAX_WRITE_GB", 100, dm::kMaxWriteGb);
    std::wstring ns = L"Bosun";
    std::wstring lane;  // the queue of a repo with a lane of its own (dm::lane_of). `ns` stays what a nested job is told, so it passes through
    std::vector<std::wstring> lanes;  // the queue of every lane config.json names, for a listing of all jobs
    const std::wstring& queue() const { return lane.empty() ? ns : lane; }
    int days = 7;
    int report_low_mb = 2048;  // bosun report --low-mb: the floor its pressure counts are against (D03 T01 §6)
    std::string bad;           // why an option was refused, when one says more than "bad options"
    int interval_s = 30;
    bool once = false;
    bool json = false;
    bool or_skip = false;  // run: at max_wait, exit 75 instead of starting anyway; the memory floor holds for slot 0 too
    // The WSL shim's own figures for status --json (D01 T01 §3), and its guest floor for a job's record.
    std::optional<uint64_t> guest_avail_mb, guest_total_mb, min_guest_mb;
    // And WSL's CPU use the shim measured (2026-12-19): a percent, or `none` with the shim unable to read /proc/stat;
    // given neither, the shim is older than the figure.
    std::optional<int> guest_cpu_pct;
    bool guest_cpu_none = false;
    std::wstring wsl_logger;
    // When the WSL shim began, in ms since 1970: acquire starts through interop up to a second later, and that much of
    // the job's wait would otherwise be missing from its line.
    std::optional<uint64_t> queued_at_ms;
    // The WSL shim's own Linux process, kept in the holder's record so the instance scanners can join the job's two
    // halves (D03 T02 §1).
    std::optional<int64_t> guest_pid;
    std::wstring guest_distro;  // and its distro: a Linux pid is unique only within one
    std::vector<std::wstring> command;
    // What a record says of the job (acquire takes them from the WSL shim; run works them out for itself).
    std::wstring repo, side, label;
};

// Returns false on a bad flag. Everything after -- is the command.
bool parse_flags(const std::vector<std::wstring>& args, Options& o) {
    for (size_t i = 0; i < args.size(); ++i) {
        const std::wstring& a = args[i];
        if (a == L"--") {
            o.command.assign(args.begin() + i + 1, args.end());
            return true;
        }
        if (a == L"--once") {
            o.once = true;
            continue;
        }
        if (a == L"--json") {
            o.json = true;
            continue;
        }
        if (a == L"--or-skip") {
            o.or_skip = true;
            continue;
        }
        if (i + 1 >= args.size()) return false;
        const std::wstring& v = args[++i];
        auto count = [&](uint64_t lo, uint64_t hi, auto& out) {
            auto n = dm::parse_count(narrow(v), lo, hi);
            if (n) out = static_cast<std::remove_reference_t<decltype(out)>>(*n);
            return n.has_value();
        };
        uint64_t guest = 0;
        if (a == L"--slots") { if (!count(0, 64, o.slots)) return false; o.limit_flags["slots"] = static_cast<uint64_t>(o.slots); }
        else if (a == L"--min-avail-mb") { if (!count(0, dm::kMaxQuantity, o.min_avail_mb)) return false; o.limit_flags["min_avail_mb"] = o.min_avail_mb; }
        else if (a == L"--max-wait") { if (!count(0, dm::kMaxQuantity, o.max_wait_s)) return false; o.limit_flags["max_wait_s"] = o.max_wait_s; }
        else if (a == L"--max-write-gb") { if (!count(0, dm::kMaxWriteGb, o.max_write_gb)) return false; }
        else if (a == L"--days") { if (!count(1, 3650, o.days)) return false; }
        else if (a == L"--low-mb") {
            if (!count(1, 65536, o.report_low_mb)) {
                o.bad = "--low-mb takes a whole number of MB from 1 to 65536, not '" + narrow(v) + "'";
                return false;
            }
        }
        else if (a == L"--interval") { if (!count(1, 86400, o.interval_s)) return false; }
        else if (a == L"--guest-avail-mb") { if (!count(0, dm::kMaxQuantity, guest)) return false; o.guest_avail_mb = guest; }
        else if (a == L"--guest-total-mb") { if (!count(0, dm::kMaxQuantity, guest)) return false; o.guest_total_mb = guest; }
        else if (a == L"--guest-cpu-pct") {
            if (v == L"none") o.guest_cpu_none = true;
            else if (!count(0, 100, guest)) return false;
            else o.guest_cpu_pct = static_cast<int>(guest);
        }
        else if (a == L"--min-guest-mb") { if (!count(0, dm::kMaxQuantity, guest)) return false; o.min_guest_mb = guest; o.limit_flags["min_guest_mb"] = guest; }
        else if (a == L"--queued-at-ms") { if (!count(0, UINT64_MAX, guest)) return false; o.queued_at_ms = guest; }
        else if (a == L"--guest-pid") { if (!count(1, INT32_MAX, guest)) return false; o.guest_pid = static_cast<int64_t>(guest); }
        else if (a == L"--guest-distro") {
            if (!dm::distro_name_ok(narrow(v))) return false;
            o.guest_distro = v;
        }
        else if (a == L"--wsl-logger") {
            if (v != L"running" && v != L"stopped" && v != L"unknown") return false;
            o.wsl_logger = v;
        }
        else if (a == L"--ns") {
            if (!dm::ns_ok(narrow(v))) {
                o.bad = "--ns takes a name without ;";
                return false;
            }
            o.ns = v;
        }
        else if (a == L"--repo") o.repo = v;
        else if (a == L"--side") {
            if (v != L"windows" && v != L"wsl") return false;
            o.side = v;
        }
        else if (a == L"--label") o.label = v;
        else return false;
    }
    return true;
}

// The guest's two figures come together or not at all, so a half-measured guest never reads as a real one.
bool parse_options(const std::vector<std::wstring>& args, Options& o) {
    return parse_flags(args, o) && o.guest_avail_mb.has_value() == o.guest_total_mb.has_value();
}

// Slot mutexes are opened by processes of either integrity level, so the
// descriptor grants the session's users access and carries a medium label.
HANDLE open_queue_mutex(const std::wstring& name) {
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:(A;;GA;;;AU)S:(ML;;NW;;;ME)", SDDL_REVISION_1, &sd, nullptr)) return nullptr;
    SECURITY_ATTRIBUTES sa{sizeof(sa), sd, FALSE};
    HANDLE h = CreateMutexW(&sa, FALSE, name.c_str());
    LocalFree(sd);
    return h;
}

HANDLE open_slot(const std::wstring& ns, int i) { return open_queue_mutex(L"Local\\" + ns + L".Slot." + std::to_wstring(i)); }

// The namespace's line: waiters block on it in one kernel wait each, which the kernel grants in the order they began
// waiting, and only its owner looks for a slot. So a slot that frees goes to the job that has waited longest, never to
// whichever poller happens to look first.
HANDLE open_line(const std::wstring& ns) { return open_queue_mutex(L"Local\\" + ns + L".Line"); }

// Whether slot i's mutex exists now: only while some process has a handle to it, a holder above all. Opened, never
// created, so asking makes no slot (D03 T02 §3: a slot above a lowered limit is found even with its record gone).
bool slot_exists(const std::wstring& ns, int i) {
    std::wstring name = L"Local\\" + ns + L".Slot." + std::to_wstring(i);
    HANDLE h = OpenMutexW(SYNCHRONIZE, FALSE, name.c_str());
    if (!h) return false;
    CloseHandle(h);
    return true;
}

struct Slot {
    HANDLE handle = nullptr;
    int index = -1;
    bool skipped = false;  // --or-skip, and max_wait passed: the job must not start
};

constexpr int kSkipped = 75;  // bosun run's exit code for a skipped job (EX_TEMPFAIL: try again later)

// Takes a slot, or returns index -1 after max_wait so that a job is delayed and never stalled for good; with --or-skip
// it is marked skipped instead, and the caller starts nothing. `reason` hears
// why it waits ("slot" while every slot it may take is held, "memory" while a free slot's floor is unmet) each time
// that changes, so the waiter's record says why without being rewritten on every poll. `leaves` says whether a free slot
// is another job's turn first (dm::leaves_slot); the mutexes alone still decide who holds a slot. `taken` runs
// with the slot and the line both held, to write the holder's record: the next job in line then always sees it.
Slot acquire_slot(const Options& o, const std::function<void(const char*)>& reason = {}, const std::function<bool()>& leaves = {},
                  const std::function<void(int)>& taken_slot = {}) {
    HANDLE line = open_line(o.queue());
    if (!line) {
        std::cerr << "[bosun] cannot open the queue's line, error " << GetLastError() << "\n";
        ExitProcess(70);
    }
    std::vector<HANDLE> handles;
    for (int i = 0; i < o.slots; ++i) {
        HANDLE h = open_slot(o.queue(), i);
        if (!h) {
            std::cerr << "[bosun] cannot open slot " << i << ", error " << GetLastError() << "\n";
            ExitProcess(70);
        }
        handles.push_back(h);
    }
    auto start = std::chrono::steady_clock::now();
    bool announced = false;
    const char* told = "slot";  // what the waiter record already says
    // Every slot handle but the one taken.
    auto close_slots = [&](int taken) {
        for (int j = 0; j < o.slots; ++j)
            if (j != taken) CloseHandle(handles[j]);
    };
    const char* why = "slot";
    int steps_aside = 0;
    auto last_aside = start;
    for (bool in_line = false;;) {
        auto waited_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
        bool over = o.max_wait_s && static_cast<uint64_t>(waited_ms) >= o.max_wait_s * 1000;
        if (!in_line && !over) {
            // Its place in line: one wait for the rest of max_wait, since a wait that ends and begins again goes to the
            // back. A holder that died leaves the line abandoned, which still hands it on.
            DWORD ms = INFINITE;
            if (o.max_wait_s) ms = static_cast<DWORD>(std::min<uint64_t>(o.max_wait_s * 1000 - static_cast<uint64_t>(waited_ms), INFINITE - 1));
            DWORD w = WaitForSingleObject(line, 0);
            if (w == WAIT_TIMEOUT) {
                if (!announced) {
                    std::cerr << "[bosun] waiting in line for a build slot\n";
                    announced = true;
                }
                w = WaitForSingleObject(line, ms);
            }
            in_line = w == WAIT_OBJECT_0 || w == WAIT_ABANDONED;
        }
        if (in_line) {
            why = "slot";
            bool aside = false;
            for (int i = 0; i < o.slots; ++i) {
                DWORD w = WaitForSingleObject(handles[i], 0);
                if (w != WAIT_OBJECT_0 && w != WAIT_ABANDONED) continue;
                if (dm::slot_admits(i, available_mb(), o.min_avail_mb, o.or_skip)) {
                    auto now = std::chrono::steady_clock::now();
                    if (now - last_aside > std::chrono::seconds(dm::kStepsForgottenS)) steps_aside = 0;
                    if (steps_aside < dm::kMaxStepsAside && leaves && leaves()) {
                        ReleaseMutex(handles[i]);
                        ++steps_aside;
                        last_aside = now;
                        aside = true;
                        why = "slot";
                        break;
                    }
                    if (taken_slot) taken_slot(i);
                    ReleaseMutex(line);
                    CloseHandle(line);
                    close_slots(i);
                    return {handles[i], i, false};
                }
                ReleaseMutex(handles[i]);
                why = "memory";
            }
            if (reason && std::strcmp(why, told) != 0) reason(why);
            told = why;
            // A slot is free but this job's own memory floor is unmet: it steps aside, so the next job in line, whose
            // floor may be lower, can take that slot, and rejoins the line at the back. Only a job waiting for a slot
            // keeps its place at the front. A job that leaves the slot to another goes to the back too, and loses nothing
            // by it: whoever is at the front leaves a free slot to the job whose turn it is (dm::leaves_slot).
            if (aside || std::strcmp(why, "memory") == 0) {
                ReleaseMutex(line);
                in_line = false;
            }
        }
        waited_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
        if (o.max_wait_s && static_cast<uint64_t>(waited_ms) >= o.max_wait_s * 1000) {
            if (in_line) ReleaseMutex(line);
            CloseHandle(line);
            close_slots(-1);
            if (o.or_skip) {
                std::cerr << "[bosun] waited " << waited_ms / 1000 << " s, not started (" << (std::strcmp(why, "memory") == 0 ? "memory" : "the place is held") << ")\n";
                return {nullptr, -1, true};
            }
            std::cerr << "[bosun] waited " << waited_ms / 1000 << " s, starting anyway without a slot\n";
            return {};
        }
        if (!announced) {
            std::cerr << "[bosun] waiting for a build slot (" << available_mb() << " MB available)\n";
            announced = true;
        }
        Sleep(500);
    }
}

// --- Slot records (D01 T01 §1): who holds each slot and who waits, beside the mutexes, which stay the authority ---

uint64_t own_process_start() {
    FILETIME created{}, exited{}, kernel{}, user{};
    GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user);
    return (uint64_t{created.dwHighDateTime} << 32) | created.dwLowDateTime;
}

uint32_t own_session() {
    DWORD session = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &session);
    return session;
}

int64_t epoch_ms() {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    uint64_t t = (uint64_t{ft.dwHighDateTime} << 32) | ft.dwLowDateTime;
    return static_cast<int64_t>(t / 10000ULL) - 11644473600000LL;  // FILETIME counts 100 ns from 1601
}

std::string utc_now() {
    SYSTEMTIME t;
    GetSystemTime(&t);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04u-%02u-%02uT%02u:%02u:%02uZ", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    return buf;
}

// %LOCALAPPDATA%\Bosun\run\<session>\<ns>\: per Windows session, as the Local\ mutexes are, and per namespace.
fs::path records_dir(const Options& o) {
    return fs::path(env(L"LOCALAPPDATA")) / L"Bosun" / L"run" / std::to_wstring(own_session()) / widen(dm::ns_dir(narrow(o.queue())));
}

dm::GitProbe windows_git_probe(const std::string& d);

// The job's repo: the one the WSL shim named, or the nearest folder above the working directory holding .git, by the
// scanner's own walk, so a .git that can't be read gives the job no repo, never the checkout above it (round 4 of
// D03 T02 §7). The scanner reads a Windows job's repo from its folder itself, with why when it can't be told.
std::optional<std::string> job_repo(const Options& o) {
    if (!o.repo.empty()) return narrow(o.repo);
    wchar_t cwd[MAX_PATH * 4];
    DWORD n = GetCurrentDirectoryW(MAX_PATH * 4, cwd);
    if (!n || n >= MAX_PATH * 4) return std::nullopt;
    return dm::repo_walk(narrow(std::wstring(cwd, n)), windows_git_probe).repo;
}

std::string job_command(const Options& o) {
    if (!o.label.empty()) return narrow(o.label);
    std::wstring line;
    for (const auto& a : o.command) line += (line.empty() ? L"" : L" ") + dm::quote_arg(a);
    return narrow(line);
}

// Publishes this job's records. A record that can't be written says so once and changes nothing the queue does.
class Records {
  public:
    explicit Records(const Options& o) : dir_(records_dir(o)) {
        base_.pid = static_cast<int64_t>(GetCurrentProcessId());
        base_.process_start = own_process_start();
        base_.started_at = utc_now();
        base_.command = job_command(o);
        base_.repo = job_repo(o);
        base_.side = o.side.empty() ? "windows" : narrow(o.side);
        base_.session = own_session();
        base_.ns = narrow(o.queue());
        base_.guest_pid = o.guest_pid;
        // The Claude Code window that started the job (the mod finds its own job by it); the WSL shim passes it on.
        std::string agent = narrow(env(L"CLAUDE_CODE_SESSION_ID"));
        if (dm::agent_session_ok(agent)) base_.agent_session = agent;
        if (!o.guest_distro.empty()) base_.guest_distro = narrow(o.guest_distro);
        min_avail_mb_ = o.min_avail_mb;
        max_wait_s_ = o.max_wait_s;
        min_guest_mb_ = o.min_guest_mb;
    }
    const dm::SlotRecord& self() const { return base_; }
    // Written as the wait starts and rewritten (temporary file, then replace) each time its reason changes.
    // Every change goes under one lock: a cancelled wait's console handler runs done() on another thread while the
    // waiting thread may be rewriting the waiter's reason (round 1 of D01 T01 §3). Once done() has run, nothing is
    // written again, so a cancelled job never republishes a record after its cleanup.
    void waiting(const char* why = "slot") {
        std::lock_guard<std::mutex> lock(mu_);
        if (closed_) return;
        dm::SlotRecord r = base_;
        r.kind = "waiter";
        r.waiting_for = why;
        r.min_avail_mb = min_avail_mb_;
        r.max_wait_s = max_wait_s_;
        waiter_ = dir_ / widen(dm::waiter_file(r.pid, r.process_start));
        write(waiter_, r);
    }
    // Called holding slot N's mutex: only its holder ever writes or removes that slot's record.
    void holding(int slot) {
        std::lock_guard<std::mutex> lock(mu_);
        if (closed_) return;
        // A reader can hold the waiter file open for a moment, which makes the removal fail: it is retried briefly, and
        // a removal that still fails stays this job's to finish when it ends (a reader also drops a waiter whose own
        // process now holds a slot, so a job is never shown both waiting and holding for longer than that).
        unsent_.erase(waiter_);  // the waiter's record goes, so an unsent version of it must never land later
        if (!remove_retrying(waiter_)) pending_.push_back(waiter_);
        waiter_.clear();
        if (slot < 0) return;  // ran without a slot: there is no holder to name
        holder_record_ = base_;
        holder_record_.kind = "holder";
        holder_record_.slot = slot;
        holder_record_.acquired_at = utc_now();
        if (slot > 0) holder_record_.min_guest_mb = min_guest_mb_;  // the shim waits for guest memory past slot 0 only
        holder_ = dir_ / widen(dm::slot_file(slot));
        write(holder_, holder_record_);
    }
    // Called holding the slot, once the command has started.
    void started() {
        std::lock_guard<std::mutex> lock(mu_);
        if (closed_ || holder_.empty()) return;
        holder_record_.command_started_at = utc_now();
        write(holder_, holder_record_);
    }
    // Called before the mutex is released, so a successor's record is never the one removed.
    void done() {
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (closed_) return;
            closed_ = true;
            unsent_.clear();
            remove_retrying(waiter_);
            remove_retrying(holder_);
            for (const auto& path : pending_) remove_retrying(path);
            waiter_.clear();
            holder_.clear();
            pending_.clear();
        }
        wake_.notify_all();
        if (retry_.joinable() && retry_.get_id() != std::this_thread::get_id()) retry_.join();
    }
    ~Records() { done(); }

  private:
    void write(const fs::path& path, const dm::SlotRecord& r) {
        std::error_code ec;
        fs::create_directories(dir_, ec);
        std::string text = dm::record_json(r);
        fs::path temp = path;
        temp += L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp";
        bool ok = !ec;
        if (ok) {
            std::ofstream out(temp, std::ios::binary | std::ios::trunc);
            out.write(text.data(), static_cast<std::streamsize>(text.size()));
            ok = static_cast<bool>(out.flush());
        }
        // A reader (status, the panel, a test) can hold the record open for a moment, which makes the replace fail with
        // a sharing violation or access denied: it is retried for up to a second, since a record is rewritten only when
        // what it says changes, so one lost replace would leave it saying the old thing for good.
        for (int attempt = 0; ok; ++attempt) {
            if (MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) break;
            DWORD error = GetLastError();
            if ((error != ERROR_SHARING_VIOLATION && error != ERROR_ACCESS_DENIED) || attempt == 20) ok = false;
            else Sleep(50);
        }
        if (ok) {
            unsent_.erase(path);
            return;
        }
        {
            DWORD error = ec ? static_cast<DWORD>(ec.value()) : GetLastError();
            fs::remove(temp, ec);
            // Kept and retried until it lands or the job ends (completion review): a record is rewritten only when what
            // it says changes, so a write lost to a longer lock or a full disk would otherwise leave it wrong for good.
            unsent_[path] = r;
            if (!retry_.joinable()) retry_ = std::thread([this] { retry_unsent(); });
            if (!warned_) {
                std::cerr << "[bosun] can't publish this job's slot record (" << narrow(path.parent_path().wstring()) << ", error " << error
                          << "): the queue works, but status can't name it\n";
                warned_ = true;
            }
        }
    }
    // Every half second, tries again each record that couldn't be written, newest version only, until the job ends.
    void retry_unsent() {
        std::unique_lock<std::mutex> lock(mu_);
        while (!closed_) {
            wake_.wait_for(lock, std::chrono::milliseconds(500));
            if (closed_) break;
            auto unsent = unsent_;
            for (const auto& [path, record] : unsent) write(path, record);
        }
    }
    // Removes the file, retrying for up to half a second while another process has it open; true once it is gone.
    static bool remove_retrying(const fs::path& path) {
        if (path.empty()) return true;
        for (int attempt = 0;; ++attempt) {
            std::error_code ec;
            fs::remove(path, ec);
            if (!ec || !fs::exists(path, ec)) return true;
            if (attempt == 10) return false;
            Sleep(50);
        }
    }
    fs::path dir_, waiter_, holder_;
    std::vector<fs::path> pending_;  // removals that failed and are retried when the job ends
    dm::SlotRecord base_, holder_record_;
    uint64_t min_avail_mb_ = 0, max_wait_s_ = 0;
    std::optional<uint64_t> min_guest_mb_;
    bool warned_ = false;
    bool closed_ = false;
    std::mutex mu_;
    std::map<fs::path, dm::SlotRecord> unsent_;  // the newest version of each record that couldn't be written
    std::condition_variable wake_;
    std::thread retry_;  // started at the first write that fails
};

// --- The job history log (D01 T01 §2) ---

double seconds_since(std::chrono::steady_clock::time_point from, std::chrono::steady_clock::time_point to) {
    return std::chrono::duration<double>(to - from).count();
}

// Appends the job's line to %LOCALAPPDATA%\Bosun\logs\jobs-<UTC date>.jsonl as one write to a handle opened for
// appending, so lines from jobs ending at once never interleave. A line that can't be written is said once, and changes
// nothing else.
void append_job_line(const dm::JobLine& j) {
    fs::path dir = fs::path(env(L"LOCALAPPDATA")) / L"Bosun" / L"logs";
    std::error_code ec;
    fs::create_directories(dir, ec);
    fs::path file = dir / (L"jobs-" + widen(j.ended_at.substr(0, 10)) + L".jsonl");
    std::string line = dm::job_line_json(j) + "\n";
    HANDLE h = CreateFileW(file.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    DWORD written = 0;
    bool ok = h != INVALID_HANDLE_VALUE && WriteFile(h, line.data(), static_cast<DWORD>(line.size()), &written, nullptr) && written == line.size();
    DWORD error = ok ? 0 : GetLastError();
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    if (!ok)
        std::cerr << "[bosun] can't add this job to the job log (" << narrow(file.wstring()) << ", error " << error
                  << "): the job ran as it would, but the Queue page won't list it\n";
}

// The line for a job of this bosun, from its Records identity and the times it kept.
dm::JobLine job_line(const Options& o, const std::string& started_at, int slot, double waited, double ran, std::optional<int64_t> code) {
    dm::JobLine j;
    j.started_at = started_at;
    int64_t ended_ms = epoch_ms();
    j.ended_at = dm::utc_stamp(ended_ms / 1000);  // the same instant as ended_ms, so the two never straddle a second
    j.ended_ms = ended_ms;
    j.ran_ms = static_cast<int64_t>(std::llround(ran * 1000));
    j.pid = static_cast<int64_t>(GetCurrentProcessId());
    j.command = job_command(o);
    j.repo = job_repo(o);
    j.side = o.side.empty() ? "windows" : narrow(o.side);
    j.ns = narrow(o.queue());
    if (slot >= 0) j.slot = slot;
    j.waited_s = waited;
    j.ran_s = ran;
    j.exit_code = code;
    j.timed_out_into_queue = slot < 0;
    return j;
}

// A job cancelled while it waits for a slot (Ctrl+C, Ctrl+Break, its console closing) still leaves its line: no slot, all
// of its time waiting, none running, and the exit code Windows gives an interrupted process. The phase decides once
// whether the slot or the cancel came first, so the line is never written for a job that went on to run.
struct WaitCancel {
    std::atomic<int> phase{0};  // 0 waiting, 1 past the wait, 2 cancelled
    const Options* o = nullptr;
    Records* records = nullptr;
    std::string started_at;
    std::chrono::steady_clock::time_point took;
};
WaitCancel g_wait;

BOOL WINAPI cancel_wait(DWORD) {
    int waiting = 0;
    if (!g_wait.phase.compare_exchange_strong(waiting, 2)) return TRUE;  // past the wait: the command takes the signal
    g_wait.records->done();
    double waited = seconds_since(g_wait.took, std::chrono::steady_clock::now());
    dm::JobLine j = job_line(*g_wait.o, g_wait.started_at, -1, waited, 0, static_cast<int32_t>(STATUS_CONTROL_C_EXIT));
    j.timed_out_into_queue = false;  // no slot because it was cancelled, not because the wait ran out
    append_job_line(j);
    ExitProcess(STATUS_CONTROL_C_EXIT);
}

// Whether a process runs, and since when; access denied is "can't tell", never "gone".
dm::ProbeAnswer probe_process(int64_t pid) {
    if (pid <= 0 || pid > UINT32_MAX) return {dm::ProbeAnswer::Gone, 0};
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
    if (!h) return {GetLastError() == ERROR_INVALID_PARAMETER ? dm::ProbeAnswer::Gone : dm::ProbeAnswer::CantTell, 0};
    DWORD code = 0;
    FILETIME created{}, exited{}, kernel{}, user{};
    dm::ProbeAnswer answer{dm::ProbeAnswer::CantTell, 0};
    if (GetExitCodeProcess(h, &code) && code != STILL_ACTIVE) answer = {dm::ProbeAnswer::Gone, 0};
    else if (GetProcessTimes(h, &created, &exited, &kernel, &user))
        answer = {dm::ProbeAnswer::Running, (uint64_t{created.dwHighDateTime} << 32) | created.dwLowDateTime};
    CloseHandle(h);
    return answer;
}

// What a reader's pass found: whether the folder could be read at all (so an unreadable folder is never taken for an
// empty queue), how many record files it couldn't read or parse, and every record it parsed and kept, with its state.
struct RecordsPass {
    bool readable = true;
    int skipped = 0;
    std::vector<dm::SeenRecord> seen;
};

// A reader's pass over the records: removes stale and superseded waiters only, and returns the rest.
RecordsPass sweep_records(const Options& o) {
    RecordsPass pass;
    std::error_code ec;
    fs::path dir = records_dir(o);
    if (!fs::exists(dir, ec)) {
        pass.readable = !ec;
        return pass;
    }
    fs::directory_iterator it(dir, ec), end;
    if (ec) {
        pass.readable = false;
        return pass;
    }
    std::vector<std::pair<fs::path, dm::SeenRecord>> found;
    // An error while advancing can also leave the iterator at its end, ending the loop before the check inside it, so
    // it is checked after the loop too: what was read is kept, and the pass says it is incomplete (completion review).
    for (; !ec && it != end; it.increment(ec)) {
        const fs::path& path = it->path();
        if (path.extension() != L".json") continue;
        std::string text;
        {
            // Closed before any removal below: Windows won't delete a file this process still has open.
            std::ifstream in(path, std::ios::binary);
            text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }
        auto record = dm::parse_record(text);
        if (!record) {  // half written, held open or not one of ours: a writer replaces it, a reader leaves it
            ++pass.skipped;
            continue;
        }
        found.push_back({path, {*record, dm::record_state(*record, probe_process)}});
    }
    if (ec) pass.readable = false;
    std::vector<dm::SlotRecord> records;
    for (const auto& [path, seen] : found) records.push_back(seen.record);
    for (const auto& [path, seen] : found) {
        if (dm::reader_removes(seen.record, seen.state, records)) {
            std::error_code gone;
            fs::remove(path, gone);
        } else {
            pass.seen.push_back(seen);
        }
    }
    return pass;
}

BOOL WINAPI ignore_ctrl(DWORD) { return TRUE; }  // The child receives Ctrl+C and decides; the parent outlives it.

// Finds the program as cmd.exe would, trying each PATHEXT extension.
std::wstring resolve_program(const std::wstring& name) {
    wchar_t buf[MAX_PATH * 4];
    std::vector<std::wstring> exts{L""};
    std::wstring pathext = env(L"PATHEXT");
    if (pathext.empty()) pathext = L".COM;.EXE;.BAT;.CMD";
    std::wstringstream ss(pathext);
    std::wstring e;
    while (std::getline(ss, e, L';')) exts.push_back(e);
    for (const auto& ext : exts) {
        if (ext.empty() && fs::path(name).extension().empty()) continue;
        DWORD n = SearchPathW(nullptr, name.c_str(), ext.empty() ? nullptr : ext.c_str(), MAX_PATH * 4, buf, nullptr);
        if (n && n < MAX_PATH * 4) return std::wstring(buf, n);
    }
    return {};
}

bool is_batch(const std::wstring& path) {
    std::wstring ext = fs::path(path).extension().wstring();
    for (auto& c : ext) c = static_cast<wchar_t>(towlower(c));
    return ext == L".cmd" || ext == L".bat";
}

// Whether the job has started something in WSL, whose work Windows can't count as the job's.
bool works_in_wsl(HANDLE job) {
    std::vector<BYTE> buf(sizeof(JOBOBJECT_BASIC_PROCESS_ID_LIST) + 1024 * sizeof(ULONG_PTR));
    auto* list = reinterpret_cast<JOBOBJECT_BASIC_PROCESS_ID_LIST*>(buf.data());
    if (!QueryInformationJobObject(job, JobObjectBasicProcessIdList, list, static_cast<DWORD>(buf.size()), nullptr)) return true;  // can't tell
    for (DWORD i = 0; i < list->NumberOfProcessIdsInList; ++i) {
        HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(list->ProcessIdList[i]));
        if (!p) continue;
        wchar_t path[MAX_PATH * 4];
        DWORD n = MAX_PATH * 4;
        bool named = QueryFullProcessImageNameW(p, 0, path, &n);
        CloseHandle(p);
        if (!named) continue;
        std::wstring name = fs::path(std::wstring(path, n)).filename().wstring();
        if (_wcsicmp(name.c_str(), L"wsl.exe") == 0 || _wcsicmp(name.c_str(), L"wslhost.exe") == 0) return true;
    }
    return false;
}

// `on_start` runs once the command is running, so its holder record can say since when.
// `on_idle` runs once when the job has done nothing for BOSUN_IDLE_S, so it can give its slot up (dm::StuckWatch).
int run_child(const Options& o, const std::function<void()>& on_start = {}, const std::function<void()>& on_idle = {}) {
    std::wstring program = resolve_program(o.command[0]);
    if (program.empty()) {
        std::wcerr << L"[bosun] command not found: " << o.command[0] << L"\n";
        return 127;
    }
    std::vector<std::wstring> rest(o.command.begin() + 1, o.command.end());
    bool batch = is_batch(program);
    auto built = dm::build_command_line(program, rest, batch);
    if (!built) {
        std::cerr << "[bosun] a batch file cannot safely receive an argument containing a line break\n";
        return 64;
    }
    std::wstring line = *built;
    std::wstring image = batch ? env(L"ComSpec") : program;

    // Ignored before the child exists, so Ctrl+C cannot strand a suspended child.
    SetConsoleCtrlHandler(ignore_ctrl, TRUE);

    // Closing the job kills the tree, so a slot is never freed while an orphaned build still runs.
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
    info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!job || !SetInformationJobObject(job, JobObjectExtendedLimitInformation, &info, sizeof(info))) {
        std::cerr << "[bosun] cannot create a job object, error " << GetLastError() << "\n";
        return 70;
    }

    STARTUPINFOW si{};

    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(image.c_str(), line.data(), nullptr, nullptr, TRUE, CREATE_SUSPENDED, nullptr, nullptr, &si, &pi)) {
        std::cerr << "[bosun] cannot start command, error " << GetLastError() << "\n";
        CloseHandle(job);
        return 126;
    }
    if (!AssignProcessToJobObject(job, pi.hProcess)) {
        std::cerr << "[bosun] cannot contain the command in a job, error " << GetLastError() << "\n";
        TerminateProcess(pi.hProcess, 70);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        CloseHandle(job);
        return 70;
    }
    ResumeThread(pi.hThread);
    if (on_start) on_start();
    // The job counts what every process in the tree writes, a child the command left behind included, so a runaway is
    // stopped wherever in the tree it is, before it fills the drive. Windows keeps no per-job count of disk writes
    // alone: this one includes bytes written to pipes, so the budget is generous enough for heavy pipelines too.
    bool over = false, late = false;
    dm::StuckWatch stuck;
    stuck.idle_s = dm::parse_count(narrow(env(L"BOSUN_IDLE_S")), 0, 604800).value_or(stuck.idle_s);
    stuck.max_run_s = dm::parse_count(narrow(env(L"BOSUN_MAX_RUN_S")), 0, 604800).value_or(stuck.max_run_s);
    ULONGLONG last = GetTickCount64();
    unsigned steps = 0;
    while (WaitForSingleObject(pi.hProcess, 1000) == WAIT_TIMEOUT) {
        JOBOBJECT_BASIC_AND_IO_ACCOUNTING_INFORMATION io{};
        bool read = QueryInformationJobObject(job, JobObjectBasicAndIoAccountingInformation, &io, sizeof(io), nullptr);
        std::optional<uint64_t> cpu_us;
        if (read) cpu_us = static_cast<uint64_t>(io.BasicInfo.TotalUserTime.QuadPart + io.BasicInfo.TotalKernelTime.QuadPart) / 10;
        ULONGLONG now = GetTickCount64();
        auto verdict = on_idle ? stuck.step(now - last, cpu_us) : dm::StuckWatch::Verdict::Fine;  // a nested run is its outer job's
        last = now;
        // Looked for now and then, not only at the deadline, so a job that starts one command after another there counts.
        if (on_idle && ++steps % 15 == 0 && works_in_wsl(job)) stuck.not_idle();
        if (verdict == dm::StuckWatch::Verdict::Idle) {
            if (works_in_wsl(job)) stuck.not_idle();
            else on_idle();
        }
        over = read && dm::over_write_budget(io.IoInfo.WriteTransferCount, o.max_write_gb);
        late = verdict == dm::StuckWatch::Verdict::TooLong;
        if (over || late) {
            TerminateJobObject(job, over ? 74 : 124);
            WaitForSingleObject(pi.hProcess, INFINITE);
            break;
        }
    }
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    late = late && code == 124;  // a command that ended by itself just before the stop keeps its own code
    if (over) {
        std::cerr << "[bosun] stopped the command and everything it started: together they wrote more than "
                  << o.max_write_gb << " GB to files and pipes (--max-write-gb). Something in it writes without a limit.\n";
        code = 74;
    } else if (late) {
        std::cerr << "[bosun] stopped the command and everything it started: it ran for " << stuck.max_run_s << " s, the most a job may (BOSUN_MAX_RUN_S)\n";
        code = 124;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CloseHandle(job);
    return static_cast<int>(code);
}

void give_up_slot(Records& records, Slot& slot);

int cmd_run(const Options& o) {
    if (o.command.empty()) {
        std::cerr << "usage: bosun run [options] -- command [args]\n";
        return 64;
    }
    const std::string held_ns = narrow(env(L"BOSUN_NS"));
    const std::string own_ns = narrow(o.ns);
    if (dm::passes_through(narrow(env(L"BOSUN_SLOT")), held_ns, own_ns, o.or_skip)) return run_child(o);  // Already inside a slot here: the outer job's record and line stand.
    std::string started_at = utc_now();
    auto took = std::chrono::steady_clock::now();
    Records records(o);
    g_wait.o = &o;
    g_wait.records = &records;
    g_wait.started_at = started_at;
    g_wait.took = took;
    SetConsoleCtrlHandler(cancel_wait, TRUE);
    records.waiting();
    Slot slot = acquire_slot(o, [&](const char* why) { records.waiting(why); },
                             [&] { return dm::leaves_slot(records.self(), sweep_records(o).seen); },
                             [&](int i) { records.holding(i); });
    int waiting = 0;
    if (!g_wait.phase.compare_exchange_strong(waiting, 1)) Sleep(INFINITE);  // cancelled meanwhile: its handler exits
    if (slot.skipped) {  // no job ran, so there is no line either
        records.done();
        return kSkipped;
    }
    if (slot.index < 0) records.holding(-1);  // a held slot's record is already written
    auto started = std::chrono::steady_clock::now();
    SetEnvironmentVariableW(L"BOSUN_SLOT", std::to_wstring(slot.index).c_str());
    // WSLENV carries the marker into WSL, so a nested run on the other side also passes through.
    std::wstring wslenv = env(L"WSLENV");
    SetEnvironmentVariableW(L"WSLENV", (wslenv.empty() ? L"BOSUN_SLOT:BOSUN_NS" : wslenv + L":BOSUN_SLOT:BOSUN_NS").c_str());
    if (slot.index >= 0) SetEnvironmentVariableW(L"BOSUN_NS", widen(held_ns.empty() ? own_ns : held_ns + ";" + own_ns).c_str());
    int code = run_child(o, [&] { records.started(); }, [&] {
        std::cerr << "[bosun] this job has done nothing for a long time, so it gave its place to the next one and goes on without it: is it stuck?\n";
        give_up_slot(records, slot);
    });
    auto ended = std::chrono::steady_clock::now();
    records.done();  // before the release, so the next holder's record is never the one removed
    if (slot.handle) ReleaseMutex(slot.handle);
    append_job_line(job_line(o, started_at, slot.index, seconds_since(took, started), seconds_since(started, ended), code));
    return code;
}

// A job that does nothing gives its slot up and goes on without one, so the jobs behind it move. The record goes before
// the slot, so the next holder's record is never the one removed.
void give_up_slot(Records& records, Slot& slot) {
    if (!slot.handle) return;
    records.done();
    ReleaseMutex(slot.handle);
    CloseHandle(slot.handle);
    slot.handle = nullptr;
}

// Holds a slot for the WSL shim until stdin closes, which happens whenever the shim exits or dies.
int cmd_acquire(const Options& o) {
    Options job = o;
    if (job.side.empty()) job.side = L"wsl";  // the WSL shim is acquire's caller
    std::string started_at = utc_now();
    auto took = std::chrono::steady_clock::now();
    // The time between the shim beginning and this process starting is waiting too; bounded at a minute, so a clock
    // that jumped between the two sides can never make a wait up.
    double interop_lag_s = 0;
    if (o.queued_at_ms) {
        int64_t lag = epoch_ms() - static_cast<int64_t>(*o.queued_at_ms);
        if (lag > 0 && lag < 60000) interop_lag_s = static_cast<double>(lag) / 1000;
    }
    Records records(job);
    records.waiting();
    Slot slot = acquire_slot(o, [&](const char* why) { records.waiting(why); },
                             [&] { return dm::leaves_slot(records.self(), sweep_records(o).seen); },
                             [&](int i) { records.holding(i); });
    if (slot.skipped) {
        records.done();
        std::cout << "skipped" << std::endl;
        return 0;
    }
    if (slot.index < 0) records.holding(-1);  // a held slot's record is already written
    std::cout << "acquired " << slot.index << std::endl;
    // The shim says "start" as its command starts (after any wait for guest memory) and "exit <code>" once it ends; the
    // pipe closing with no code means the shim went away.
    auto started = std::chrono::steady_clock::now();
    bool told_start = false;
    bool told_skip = false;
    std::optional<int64_t> code;
    std::string pending;
    char buf[256];
    DWORD got = 0;
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    while (ReadFile(in, buf, sizeof(buf), &got, nullptr) && got) {
        pending.append(buf, got);
        for (size_t end; (end = pending.find('\n')) != std::string::npos; pending.erase(0, end + 1)) {
            std::string line = pending.substr(0, end);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line == "skip") told_skip = true;
            if (line == "idle") give_up_slot(records, slot);
            if (line == "start" && !told_start) {
                started = std::chrono::steady_clock::now();
                told_start = true;
                records.started();
            } else if (line.rfind("exit ", 0) == 0 && line.size() > 5 && line.size() < 25) {
                char* tail = nullptr;
                long long value = std::strtoll(line.c_str() + 5, &tail, 10);
                if (tail && *tail == '\0') code = value;
            }
        }
    }
    auto ended = std::chrono::steady_clock::now();
    if (!told_start) started = ended;  // the command never started: all of it was waiting, none of it running
    records.done();
    if (slot.handle) ReleaseMutex(slot.handle);
    if (told_skip && !told_start) return 0;  // --or-skip in the guest: no job ran, so there is no line
    append_job_line(job_line(job, started_at, slot.index, seconds_since(took, started) + interop_lag_s, seconds_since(started, ended), code));
    return 0;
}

void fill_status_extras(dm::StatusInput& in, const Options& o);

// The PC's CPU use: the share of its processors' time that was busy (GetSystemTimes), the measure top gives inside WSL.
// With Hyper-V's root scheduler (the default since Windows 10 1803) the WSL VM's processors run as threads of Windows,
// so this counts WSL's work too: on 2026-12-19 it stayed within 2 points of the hypervisor's own run time with WSL busy.
// Task Manager shows Processor Utility instead, which reads higher while cores boost past base speed. Utility comes only
// through a performance counter, and opening one costs about 300 ms of processor time in each new process, more than a
// read every 5 s should spend. A rate needs two readings: the first is taken as status starts and the second once
// kCpuSampleMs have gone, so the rest of status fills the wait. Nothing polls between calls.
class CpuSample {
public:
    static constexpr ULONGLONG kCpuSampleMs = 250;
    // The error is kept at the failed call (review of 46b0ac8): status makes other calls before finish reads it.
    CpuSample() : read_(times(first_)), error_(read_ ? 0 : GetLastError()), started_(GetTickCount64()) {}
    // The figure, or nothing with why.
    std::optional<int> finish(std::string& why) {
        dm::CpuTimes last;
        if (read_) {
            ULONGLONG gone = GetTickCount64() - started_;
            if (gone < kCpuSampleMs) Sleep(static_cast<DWORD>(kCpuSampleMs - gone));
        }
        if (!read_ || !times(last)) {
            DWORD error = read_ ? GetLastError() : error_;
            why = "Windows' processor times can't be read (error " + std::to_string(error) + ")";
            return std::nullopt;
        }
        auto pct = dm::busy_between(first_, last);
        if (!pct) why = "Windows' processor times didn't move between two readings";
        return pct;
    }

private:
    static bool times(dm::CpuTimes& out) {
        FILETIME idle{}, kernel{}, user{};
        if (!GetSystemTimes(&idle, &kernel, &user)) return false;
        auto v = [](const FILETIME& f) { return (uint64_t{f.dwHighDateTime} << 32) | f.dwLowDateTime; };
        out = dm::CpuTimes{v(idle), v(kernel), v(user)};
        return true;
    }
    dm::CpuTimes first_;
    bool read_;
    DWORD error_;
    ULONGLONG started_;
};
int cmd_status(const Options& o) {
    // Only the JSON reader draws CPU: the text status stays as quick as it was.
    std::optional<CpuSample> cpu;
    if (o.json) cpu.emplace();
    // Stale waiters go; holders' records are only ever their holders' to change. A folder that can't be read is said,
    // never shown as an empty queue.
    RecordsPass pass = sweep_records(o);
    int busy = 0;
    std::vector<std::optional<bool>> held;
    // A slot above a lowered limit is still probed while a holder's record names it, or while its mutex exists at all
    // (a holder whose record is gone still holds it), so its job never vanishes.
    int probed = dm::slots_to_probe(o.slots, pass.seen);
    for (int i = probed; i < 64; ++i)
        if (slot_exists(o.queue(), i)) probed = i + 1;
    for (int i = 0; i < probed; ++i) {
        HANDLE h = open_slot(o.queue(), i);
        if (!h) {  // can't be told; the text count has always treated it as free
            held.push_back(std::nullopt);
            continue;
        }
        DWORD w = WaitForSingleObject(h, 0);
        if (w == WAIT_OBJECT_0 || w == WAIT_ABANDONED) {
            ReleaseMutex(h);
            held.push_back(false);
        } else if (w == WAIT_TIMEOUT) {
            ++busy;
            held.push_back(true);
        } else {
            ++busy;
            held.push_back(std::nullopt);
        }
        CloseHandle(h);
    }
    MEMORYSTATUSEX m{};
    m.dwLength = sizeof(m);
    bool measured = GlobalMemoryStatusEx(&m) != 0;
    HANDLE logger = OpenMutexW(SYNCHRONIZE, FALSE, L"Local\\Bosun.Logger");
    DWORD logger_error = logger ? 0 : GetLastError();
    std::string logger_says = dm::logger_state(logger != nullptr, logger_error);
    if (logger) CloseHandle(logger);
    if (o.json) {
        dm::StatusInput in;
        in.ns = narrow(o.queue());
        in.at = utc_now();
        in.busy = held;
        in.limit = o.slots;
        in.records = pass.seen;
        in.records_readable = pass.readable;
        in.records_skipped = pass.skipped;
        in.records_dir = narrow(records_dir(o).wstring());
        if (measured) {
            in.available_mb = m.ullAvailPhys / (1024 * 1024);
            in.total_mb = m.ullTotalPhys / (1024 * 1024);
        }
        in.min_avail_mb = o.min_avail_mb;
        if (o.guest_avail_mb) in.guest = dm::GuestFigures{*o.guest_avail_mb, *o.guest_total_mb, o.min_guest_mb.value_or(0)};
        in.windows_logger = logger_says;
        if (!o.wsl_logger.empty()) in.wsl_logger = o.wsl_logger == L"running" ? "running" : o.wsl_logger == L"stopped" ? "not running" : "unknown";
        fill_status_extras(in, o);
        in.cpu_pct = cpu->finish(in.cpu_why);
        std::cout << dm::status_json(in) << "\n";
        return 0;
    }
    std::cout << "slots busy: " << busy << " of " << o.slots << "\n";
    std::cout << "available: " << available_mb() << " of " << m.ullTotalPhys / (1024 * 1024) << " MB\n";
    std::cout << "logger: " << logger_says;
    if (logger_says == "unknown") std::cout << " (error " << logger_error << " opening its mutex)";
    std::cout << "\n";
    if (o.ns == L"Bosun")
        for (const auto& queue : o.lanes) {
            Options other = o;
            other.lane = queue;
            RecordsPass lane = sweep_records(other);
            auto count = [&](const char* kind) {
                return std::count_if(lane.seen.begin(), lane.seen.end(), [&](const dm::SeenRecord& s) { return s.record.kind == kind && s.state != dm::RecordState::Stale; });
            };
            std::cout << "lane " << narrow(queue).substr(6) << ": " << (count("holder") ? "busy" : "free") << ", " << count("waiter") << " waiting\n";
        }
    if (!pass.readable) std::cout << "records: unavailable (" << narrow(records_dir(o).wstring()) << " can't be read), so who holds and waits can't be named\n";
    return 0;
}

fs::path log_dir() {
    fs::path p = fs::path(env(L"LOCALAPPDATA")) / L"Bosun" / L"logs";
    std::error_code ec;  // a folder that can't be made is reported where it is written to, never thrown here
    fs::create_directories(p, ec);
    return p;
}

// UTC on both sides, so samples still join if Windows and WSL disagree on the time zone.
std::string now_iso() {
    SYSTEMTIME t;
    GetSystemTime(&t);
    char buf[32];
    snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    return buf;
}

std::string date_days_ago(int days) {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER u{};
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    u.QuadPart -= static_cast<uint64_t>(days) * 864000000000ULL;
    ft.dwLowDateTime = u.LowPart;
    ft.dwHighDateTime = u.HighPart;
    SYSTEMTIME st;
    FileTimeToSystemTime(&ft, &st);
    char buf[16];
    snprintf(buf, sizeof(buf), "%04d-%02d-%02d", st.wYear, st.wMonth, st.wDay);
    return buf;
}

// The date from a name such as windows-2026-11-07.csv, or empty for any other file.
// The date at the end of a log's name: the memory logs (.csv) and the job logs (.jsonl) alike.
std::string file_date(const fs::path& p) {
    std::string stem = narrow(p.stem().wstring());
    bool log = p.extension() == L".csv" || p.extension() == L".jsonl";
    return stem.size() >= 10 && log ? stem.substr(stem.size() - 10) : std::string{};
}

struct Proc {
    ULONG_PTR pid = 0, ppid = 0;
    std::string name;
    uint64_t private_bytes = 0, ws_bytes = 0;
};

// The one API that reports memory for every process, including ones this user cannot open.
// `ok`, when given, is false when the list could not be taken at all: an empty list is then not "no processes".
std::vector<Proc> snapshot_processes(bool* ok = nullptr) {
    using QueryFn = NTSTATUS(NTAPI*)(ULONG, PVOID, ULONG, PULONG);
    static auto query = reinterpret_cast<QueryFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQuerySystemInformation"));
    std::vector<BYTE> buf(1 << 20);
    ULONG needed = 0;
    NTSTATUS st;
    while ((st = query(SystemProcessInformation, buf.data(), static_cast<ULONG>(buf.size()), &needed)) == static_cast<NTSTATUS>(0xC0000004L))
        buf.resize(std::max<size_t>(buf.size() * 2, needed + 65536));
    std::vector<Proc> out;
    if (ok) *ok = st >= 0;
    if (st < 0) return out;
    auto* p = reinterpret_cast<SYSTEM_PROCESS_INFORMATION*>(buf.data());
    for (;;) {
        if (p->UniqueProcessId) {
            Proc r;
            r.pid = reinterpret_cast<ULONG_PTR>(p->UniqueProcessId);
            r.ppid = reinterpret_cast<ULONG_PTR>(p->Reserved2);  // InheritedFromUniqueProcessId; winternl.h leaves it unnamed.
            r.name = narrow(std::wstring(p->ImageName.Buffer, p->ImageName.Length / sizeof(wchar_t)));
            r.private_bytes = p->PrivatePageCount;
            r.ws_bytes = p->WorkingSetSize;
            out.push_back(std::move(r));
        }
        if (!p->NextEntryOffset) break;
        p = reinterpret_cast<SYSTEM_PROCESS_INFORMATION*>(reinterpret_cast<BYTE*>(p) + p->NextEntryOffset);
    }
    return out;
}

// A process's command line (ProcessCommandLineInformation, Windows 8.1 and later, with only the limited query right),
// or nothing when it can't be opened or asked (D03 T02 §5: an editor's windows are its renderers that carry
// --vscode-window-config).
std::optional<std::wstring> process_command_line(ULONG_PTR pid) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
    if (!h) return std::nullopt;
    using QueryFn = NTSTATUS(NTAPI*)(HANDLE, PROCESSINFOCLASS, PVOID, ULONG, PULONG);
    static auto query = reinterpret_cast<QueryFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationProcess"));
    const auto kCommandLine = static_cast<PROCESSINFOCLASS>(60);  // ProcessCommandLineInformation
    std::vector<BYTE> buf(8192);
    ULONG needed = 0;
    NTSTATUS st = query(h, kCommandLine, buf.data(), static_cast<ULONG>(buf.size()), &needed);
    if (st < 0 && needed > buf.size() && needed < (1u << 20)) {
        buf.resize(needed);
        st = query(h, kCommandLine, buf.data(), static_cast<ULONG>(buf.size()), &needed);
    }
    CloseHandle(h);
    if (st < 0) return std::nullopt;
    auto* line = reinterpret_cast<UNICODE_STRING*>(buf.data());
    if (!line->Buffer) return std::wstring();
    return std::wstring(line->Buffer, line->Length / sizeof(wchar_t));
}

// The CLI beside an editor's own executable (`<install>\bin\<name>.cmd`, as VS Code and its forks ship it), or empty
// when there is none: the installer is then told which editor to act on (completion review of D03 T02 §5).
std::string editor_cli(ULONG_PTR pid) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
    if (!h) return "";
    wchar_t image[MAX_PATH * 4];
    DWORD size = static_cast<DWORD>(std::size(image));
    BOOL ok = QueryFullProcessImageNameW(h, 0, image, &size);
    CloseHandle(h);
    if (!ok) return "";
    std::error_code ec;
    fs::path bin = fs::path(std::wstring(image, size)).parent_path() / L"bin";
    if (!fs::is_directory(bin, ec)) return "";
    std::vector<fs::path> found;
    for (fs::directory_iterator it(bin, ec), end; !ec && it != end; it.increment(ec))
        if (it->path().extension() == L".cmd") found.push_back(it->path());
    std::sort(found.begin(), found.end());
    return found.empty() ? "" : narrow(found.front().wstring());
}

// WORKAROUND: Windows has no public API for another process's working directory.
// This reads it from the process parameters, read-only, at offsets stable on x64 Windows.
std::wstring process_cwd(ULONG_PTR pid) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_READ, FALSE, static_cast<DWORD>(pid));
    if (!h) return {};
    std::wstring result;
    PROCESS_BASIC_INFORMATION pbi{};
    using QueryFn = NTSTATUS(NTAPI*)(HANDLE, PROCESSINFOCLASS, PVOID, ULONG, PULONG);
    static auto query = reinterpret_cast<QueryFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationProcess"));
    if (query(h, ProcessBasicInformation, &pbi, sizeof(pbi), nullptr) >= 0 && pbi.PebBaseAddress) {
        BYTE* params = nullptr;
        UNICODE_STRING dir{};
        BYTE* peb = reinterpret_cast<BYTE*>(pbi.PebBaseAddress);
        if (ReadProcessMemory(h, peb + 0x20, &params, sizeof(params), nullptr) && params &&
            ReadProcessMemory(h, params + 0x38, &dir, sizeof(dir), nullptr) && dir.Buffer && dir.Length && dir.Length < 8192) {
            std::wstring w(dir.Length / sizeof(wchar_t), L'\0');
            if (ReadProcessMemory(h, dir.Buffer, w.data(), dir.Length, nullptr)) result = std::move(w);
        }
    }
    CloseHandle(h);
    return result;
}

std::optional<std::set<std::string>> wsl_running_distros(std::string& why, std::string& said);

// The distros running now, asked once for every caller within three seconds, from any thread (round 5 of D03 T02 §7):
// one answer for a scan's editor roots, its processes' folders and every link a `.git` probe follows. `said` is
// wsl.exe's own words when it named none. The cache is never freed, so a lookup thread left running at exit can't use
// it after it is gone.
std::optional<std::set<std::string>> running_distros_now(std::string& said) {
    struct Cache {
        std::mutex lock;
        std::chrono::steady_clock::time_point at{};
        bool asked = false;
        std::optional<std::set<std::string>> running;
        std::string said;
    };
    static Cache* cache = new Cache();
    std::lock_guard<std::mutex> hold(cache->lock);
    auto now = std::chrono::steady_clock::now();
    if (!cache->asked || now - cache->at > std::chrono::seconds(3)) {
        std::string unread, words;
        cache->running = wsl_running_distros(unread, words);
        cache->said = cache->running ? words : unread;
        cache->at = now;
        cache->asked = true;
    }
    said = cache->said;
    return cache->running;
}

// The distro whose share a Windows path is in: \\wsl.localhost\<distro>, \\wsl$\<distro>, their \\?\UNC forms, or
// under BOSUN_WSL_SHARE (a test's own share root). The name as the path spells it.
std::optional<std::string> wsl_share_distro(std::wstring path) {
    std::replace(path.begin(), path.end(), L'/', L'\\');
    std::vector<std::wstring> roots{L"\\\\wsl.localhost", L"\\\\wsl$", L"\\\\?\\UNC\\wsl.localhost", L"\\\\?\\UNC\\wsl$"};
    std::wstring test = env(L"BOSUN_WSL_SHARE");
    if (!test.empty()) {
        std::replace(test.begin(), test.end(), L'/', L'\\');
        while (!test.empty() && test.back() == L'\\') test.pop_back();
        roots.insert(roots.begin(), test);
    }
    for (const auto& root : roots) {
        if (root.empty() || path.size() <= root.size() + 1 || _wcsnicmp(path.c_str(), root.c_str(), root.size()) != 0) continue;
        if (path[root.size()] != L'\\') continue;
        size_t end = path.find(L'\\', root.size() + 1);
        std::wstring name = path.substr(root.size() + 1, end == std::wstring::npos ? std::wstring::npos : end - root.size() - 1);
        if (!name.empty()) return narrow(name);
    }
    return std::nullopt;
}

// Why a path in a distro's share may not be touched now: its distro is not seen running, so a look there would start it
// (D03 T02 §7). Nothing for a path outside any share, or in a running distro's.
std::optional<std::string> share_not_running(const std::wstring& path) {
    auto distro = wsl_share_distro(path);
    if (!distro) return std::nullopt;
    std::string said;
    auto running = running_distros_now(said);
    if (running)
        for (const auto& name : *running)
            if (_stricmp(name.c_str(), distro->c_str()) == 0) return std::nullopt;
    return *distro + " was not seen running" + (said.empty() ? std::string() : " (wsl.exe: " + said + ")");
}

// What a drive letter stands for, read from this session's own tables without a look at the target (round 6 of D03 T02
// §7): a mapped network drive's share (WNetGetConnectionW), or a subst drive's folder (QueryDosDeviceW), followed up to
// four drives deep. Nothing for a drive that is a disk of its own, or a path with no drive letter.
std::optional<fs::path> drive_stands_for(const fs::path& path) {
    // The whole path is carried through each drive (round 8 of D03 T02 §7): Y: standing for X:\team, and X: for a share,
    // makes Y:\app the share's team\app, never its app. An extended-length path's drive (\\?\Y:) is the same drive.
    fs::path at = path;
    bool moved = false;
    for (int depth = 0; depth < 4; ++depth) {
        std::wstring name = at.root_name().wstring();
        bool extended = name.rfind(L"\\\\?\\", 0) == 0;
        if (extended) name = name.substr(4);
        if (name.size() != 2 || name[1] != L':') break;
        wchar_t remote[1024];
        DWORD size = 1024;
        std::wstring target;
        if (WNetGetConnectionW(name.c_str(), remote, &size) == NO_ERROR) {
            target = remote;
        } else {
            wchar_t device[1024];
            if (!QueryDosDeviceW(name.c_str(), device, 1024)) break;
            std::wstring d = device;
            if (d.rfind(L"\\??\\UNC\\", 0) == 0) target = L"\\\\" + d.substr(8);
            else if (d.rfind(L"\\??\\", 0) == 0) target = d.substr(4);
            else break;  // a device of its own: a disk
        }
        at = fs::path(target) / at.relative_path();
        moved = true;
    }
    if (!moved) return std::nullopt;
    return at;
}

// Follows a path's links one part at a time, asking share_not_running before each look, so nothing a probe touches can
// start a distro that was shut down (round 5 of D03 T02 §7: a .git link into a stopped distro's share started it, after
// rounds 3 and 4 had each closed one road there). The walk is the gate only: it stops, saying nothing, where a part is
// missing or can't be read, and the probe then reports that itself; it says why only when a share is not to be touched.
std::optional<std::string> links_stay_off_stopped_shares(const fs::path& start) {
    fs::path begin = start;
    // A drive letter mapped or substituted onto a share is that share (round 6): it holds no link to follow, and a look
    // through it reaches the distro all the same.
    if (auto stands = drive_stands_for(start)) begin = *stands;
    std::deque<fs::path> todo(begin.begin(), begin.end());
    fs::path done;
    for (int hops = 0; !todo.empty();) {
        fs::path part = todo.front();
        todo.pop_front();
        fs::path next = done.empty() ? part : done / part;
        if (next.relative_path().empty()) { done = next; continue; }  // a root: nothing to look at yet
        if (auto why = share_not_running(next.wstring())) return "it leads into a distro's share, and " + *why;
        // Inside a running distro's share the guest resolves its own links, which stay in that distro (and name Linux
        // paths a Windows walk would misread): the gate is passed.
        if (wsl_share_distro(next.wstring())) return std::nullopt;
        std::error_code ec;
        auto st = fs::symlink_status(next, ec);
        if (ec || st.type() == fs::file_type::not_found) return std::nullopt;
        if (st.type() != fs::file_type::symlink && st.type() != fs::file_type::junction) { done = next; continue; }
        if (++hops > 40) return std::nullopt;  // a loop: the probe's own look reports it
        fs::path to = fs::read_symlink(next, ec);
        if (ec) return std::nullopt;
        if (to.is_relative()) to = done / to;
        if (auto stands = drive_stands_for(to)) to = *stands;
        std::deque<fs::path> rest(to.begin(), to.end());
        rest.insert(rest.end(), todo.begin(), todo.end());
        todo.swap(rest);
        done.clear();
    }
    return std::nullopt;
}

// One `.git` entry: there, not there, or why it can't be told. An entry that is itself a link counts as there only when
// its target is (round 1 of D03 T02 §7): a link pointing nowhere is a failure, never "no repo here".
dm::GitProbe git_probe_at(const fs::path& git) {
    std::error_code ec;
    // Every link on the way is followed by hand first, so no look below can reach a stopped distro (round 5).
    if (auto why = links_stay_off_stopped_shares(git)) return {false, *why};
    // The folder itself first (round 2): a folder that has gone (renamed while a window or a process is in it) is no
    // folder outside Git, so the walk must not go on to a checkout above it.
    auto still_a_folder = [&]() -> std::optional<std::string> {
        std::error_code fec;
        auto folder = fs::status(git.parent_path(), fec);
        if (fec || folder.type() == fs::file_type::not_found)
            return fec && fec != std::errc::no_such_file_or_directory ? fec.message() : std::string("the folder is no longer there");
        if (folder.type() != fs::file_type::directory) return std::string("it is no longer a folder");  // round 3
        return std::nullopt;
    };
    if (auto gone = still_a_folder()) return {false, *gone};
    auto own = fs::symlink_status(git, ec);
    if (ec && ec != std::errc::no_such_file_or_directory) return {false, ec.message()};
    if (ec || own.type() == fs::file_type::not_found) {
        // No .git here only while the folder is still there to have none (round 3: a rename between the two looks).
        if (auto gone = still_a_folder()) return {false, *gone};
        return {};
    }
    // A junction is a link too (any user can make one), and the standard library names it apart from a symlink.
    if (own.type() != fs::file_type::symlink && own.type() != fs::file_type::junction) return {true, std::nullopt};
    auto target = fs::status(git, ec);
    if (ec || target.type() == fs::file_type::not_found) return {false, "its .git is a link to " + (ec ? ec.message() : std::string("nothing there"))};
    return {true, std::nullopt};
}

// A `.git` probe on Windows: there, not there, or the error (D03 T02 §7). A share's folders start at //server/share, and
// nothing above it can hold a repo (D03 T02 §4, round 1).
// The path Windows is given for a folder the walk names in its plain form. `extended` (round 8 of D03 T02 §7) keeps the
// \\?\ form the folder came in, so Windows does not rewrite its name: "project." stays "project.", never "project".
fs::path windows_folder(const std::string& d, bool extended) {
    std::wstring w = widen(d);
    std::replace(w.begin(), w.end(), L'/', L'\\');
    if (extended) w = w.rfind(L"\\\\", 0) == 0 ? L"\\\\?\\UNC\\" + w.substr(2) : L"\\\\?\\" + w;
    return fs::path(w);
}

dm::GitProbe windows_git_probe(const std::string& d, bool extended) {
    if (d.rfind("//", 0) == 0 && std::count(d.begin() + 2, d.end(), '/') < 1) return {};
    if (!d.empty() && d[0] == '/' && d.rfind("//", 0) != 0) return {};  // what is left above a share: no folder
    return git_probe_at(windows_folder(d, extended) / L".git");
}

dm::GitProbe windows_git_probe(const std::string& d) { return windows_git_probe(d, false); }

// A folder's repo, found, absent or not told with why (D03 T02 §7), cached by folder for the scan.
dm::RepoAnswer repo_answer_for_dir(const std::wstring& asked, std::unordered_map<std::wstring, dm::RepoAnswer>& cache) {
    auto it = cache.find(asked);
    if (it != cache.end()) return it->second;
    dm::RepoAnswer answer;
    // An extended-length path names the same folder as its plain form (round 7 of D03 T02 §7): the \\?\ prefix comes off
    // a drive path, and \\?\UNC\ becomes the share's two backslashes. Any other form is said on the row, never taken for
    // "not in a repo".
    std::wstring dir = asked;
    bool extended = true;
    if (dir.rfind(L"\\\\?\\UNC\\", 0) == 0) dir = L"\\\\" + dir.substr(8);
    else if (dir.rfind(L"\\\\?\\", 0) == 0 && dir.size() >= 6 && dir[5] == L':') dir = dir.substr(4);
    else extended = false;
    bool share = dir.size() > 2 && dir[0] == L'\\' && dir[1] == L'\\' && dir[2] != L'?' && dir[2] != L'.';
    if (!((dir.size() >= 2 && dir[1] == L':') || share)) {
        answer.why = narrow(asked) + " can't be looked up for a repo: it is neither on a drive nor on a share";
    } else {
        // The plain form names the folders; Windows is given the form the folder came in (round 8).
        answer = dm::repo_walk(narrow(dir), [extended](const std::string& d) { return windows_git_probe(d, extended); });
        if (answer.repo) {
            // A working directory can carry any letter case, so use the name stored on disk.
            std::error_code ec;
            fs::path real = fs::canonical(windows_folder(*answer.repo, extended), ec);
            if (!ec) {
                std::wstring named = real.wstring();
                if (named.rfind(L"\\\\?\\UNC\\", 0) == 0) named = L"\\\\" + named.substr(8);
                else if (named.rfind(L"\\\\?\\", 0) == 0) named = named.substr(4);
                answer.repo = narrow(fs::path(named).generic_wstring());
            }
        }
    }
    cache[asked] = answer;
    return answer;
}

// The repo alone, for callers that only group by it (the sampler): a lookup that could not tell is no repo there.
std::string repo_for_dir(const std::wstring& dir, std::unordered_map<std::wstring, std::string>& cache) {
    auto it = cache.find(dir);
    if (it != cache.end()) return it->second;
    std::unordered_map<std::wstring, dm::RepoAnswer> answers;
    return cache[dir] = repo_answer_for_dir(dir, answers).repo.value_or("");
}

// Repo lookups within one scan's time (D03 T02 §4, round 1): every folder is looked up on a thread of its own, waited
// for only until the scan's deadline (D03 T02 §7, round 1: a fixed drive's too, since a link can lead onto a share), so a
// share that stopped answering (a VPN gone) costs that folder its repo, never the whole scan. A lookup still waiting is
// left to end with the process, and the folder is named in `late`.
struct RepoLookup {
    std::unordered_map<std::wstring, dm::RepoAnswer> cache;
    std::chrono::steady_clock::time_point deadline;
    std::vector<std::wstring> late;
};

// `find` on a thread of its own, waited for until the scan's deadline; `key` names the folder (its cache entry, and
// what `late` says when it did not answer in time).
dm::RepoAnswer lookup_bounded(const std::wstring& key, RepoLookup& look, std::function<dm::RepoAnswer()> find) {
    auto it = look.cache.find(key);
    if (it != look.cache.end()) return it->second;
    auto late = [&] {
        look.late.push_back(key);
        return dm::RepoAnswer{std::nullopt, narrow(key) + " did not answer within the scan's time"};
    };
    if (std::chrono::steady_clock::now() >= look.deadline) return late();
    auto answer = std::make_shared<std::promise<dm::RepoAnswer>>();
    auto future = answer->get_future();
    // A thread that can't be made (the process at its limit) is that folder's reason, never the scan's end (round 6).
    try {
    std::thread([find = std::move(find), answer] {
        try {
            answer->set_value(find());
        } catch (const std::exception& e) {
            answer->set_value(dm::RepoAnswer{std::nullopt, std::string("the repo lookup failed: ") + e.what()});
        } catch (...) {
            answer->set_value(dm::RepoAnswer{std::nullopt, "the repo lookup failed"});
        }
    }).detach();
    } catch (const std::system_error& e) {
        return look.cache[key] = dm::RepoAnswer{std::nullopt, narrow(key) + " could not be looked up: no thread for it (" + e.what() + ")"};
    }
    if (future.wait_until(look.deadline) != std::future_status::ready) return late();
    return look.cache[key] = future.get();
}

dm::RepoAnswer repo_bounded(const std::wstring& dir, RepoLookup& look) {
    auto it = look.cache.find(dir);
    if (it != look.cache.end()) return it->second;
    // Every folder on a thread of its own, a fixed drive's too (round 1 of D03 T02 §7): a link on it can lead onto a share
    // that has stopped answering, and the scan's deadline must hold for that as for a network drive.
    return lookup_bounded(dir, look, [dir] {
        std::unordered_map<std::wstring, dm::RepoAnswer> own;
        return repo_answer_for_dir(dir, own);
    });
}

// Replaces current-<side>.json (D01 T01 §4): a temporary file in the folder moved over the old one, so a reader sees
// the old snapshot or the new one, never part of either. The move is retried for up to a second while a reader holds
// the file open; a snapshot that still can't be replaced keeps the old one, removes its temporary file, is said once
// per logger run and is written again at the next sample.
// Renames `from` over `to` with POSIX semantics (Windows 10 1809 and later, on NTFS): the replace succeeds even while a
// reader holds the old file open sharing delete, and that reader goes on reading the old file. MoveFileExW refuses
// that case with access denied, so a panel reading the snapshot would block every replace.
bool posix_replace(const fs::path& from, const fs::path& to) {
    HANDLE h = CreateFileW(from.c_str(), DELETE | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    std::wstring target = to.wstring();
    std::vector<BYTE> buf(sizeof(FILE_RENAME_INFO) + target.size() * sizeof(wchar_t), 0);
    auto* info = reinterpret_cast<FILE_RENAME_INFO*>(buf.data());
    // The first member is a union of ReplaceIfExists and, for FileRenameInfoEx, Flags: written as the DWORD so the
    // code doesn't depend on the SDK naming the union's second member.
    constexpr DWORD kReplaceIfExists = 0x1, kPosixSemantics = 0x2;  // FILE_RENAME_FLAG_*
    *reinterpret_cast<DWORD*>(buf.data()) = kReplaceIfExists | kPosixSemantics;
    info->RootDirectory = nullptr;
    info->FileNameLength = static_cast<DWORD>(target.size() * sizeof(wchar_t));
    std::memcpy(info->FileName, target.data(), info->FileNameLength);
    constexpr auto kFileRenameInfoEx = static_cast<FILE_INFO_BY_HANDLE_CLASS>(22);
    BOOL ok = SetFileInformationByHandle(h, kFileRenameInfoEx, info, static_cast<DWORD>(buf.size()));
    DWORD error = ok ? 0 : GetLastError();
    CloseHandle(h);
    SetLastError(error);
    return ok != 0;
}

void publish_snapshot(const fs::path& path, const std::string& text) {
    static bool warned = false;
    fs::path temp = path;
    temp += L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp";
    bool ok = false;
    DWORD error = 0;
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        ok = static_cast<bool>(out.flush());
        if (!ok) error = GetLastError();
    }
    for (int attempt = 0; ok; ++attempt) {
        if (posix_replace(temp, path)) return;
        // Where POSIX renames aren't supported (an older Windows, a FAT or network drive) the classic replace still is.
        if (MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return;
        error = GetLastError();
        if ((error != ERROR_SHARING_VIOLATION && error != ERROR_ACCESS_DENIED) || attempt == 20) ok = false;
        else Sleep(50);
    }
    std::error_code ec;
    fs::remove(temp, ec);
    if (!warned) {
        std::cerr << "[bosun] can't replace the live snapshot " << narrow(path.wstring()) << " (error " << error
                  << "): the previous one stays, and the next sample tries again\n";
        warned = true;
    }
}

void write_sample(PDH_HCOUNTER counter, std::unordered_map<std::wstring, std::string>& cache, int interval_s) {
    auto procs = snapshot_processes();
    std::unordered_map<ULONG_PTR, size_t> by_pid;
    std::unordered_map<ULONG_PTR, std::string> own_repo;
    for (size_t i = 0; i < procs.size(); ++i) {
        by_pid[procs[i].pid] = i;
        own_repo[procs[i].pid] = repo_for_dir(process_cwd(procs[i].pid), cache);
    }
    struct Group { int64_t count = 0; uint64_t priv = 0, ws = 0; };
    std::map<std::string, Group> repos, names;
    for (const auto& p : procs) {
        std::string repo;
        ULONG_PTR cur = p.pid;
        for (int depth = 0; depth < 16 && repo.empty(); ++depth) {
            repo = own_repo[cur];
            auto it = by_pid.find(cur);
            if (it == by_pid.end()) break;
            cur = procs[it->second].ppid;
        }
        if (!repo.empty()) {
            auto& g = repos[repo];
            ++g.count; g.priv += p.private_bytes; g.ws += p.ws_bytes;
        }
        auto& n = names[p.name];
        ++n.count; n.priv += p.private_bytes; n.ws += p.ws_bytes;
    }

    std::string ts = now_iso();
    std::ostringstream o;
    auto row = [&](const char* kind, const std::string& name, int64_t count, int64_t priv, int64_t rss) {
        o << ts << ",win," << kind << "," << dm::csv_name(name) << "," << count << "," << priv << "," << rss << "\n";
    };
    constexpr uint64_t MB = 1024 * 1024;
    // The live snapshot (D01 T01 §4) holds the same figures as this sample's rows; what wasn't measured is null there
    // and has no row here, never a 0.
    dm::Snapshot snap;
    snap.side = "windows";
    snap.at = ts + "Z";
    snap.interval_s = interval_s;
    MEMORYSTATUSEX m{};
    m.dwLength = sizeof(m);
    std::optional<int64_t> avail, total, commit, limit, pages;
    if (GlobalMemoryStatusEx(&m)) {
        avail = static_cast<int64_t>(m.ullAvailPhys / MB);
        total = static_cast<int64_t>(m.ullTotalPhys / MB);
        commit = static_cast<int64_t>((m.ullTotalPageFile - m.ullAvailPageFile) / MB);
        limit = static_cast<int64_t>(m.ullTotalPageFile / MB);
        row("sys", "available_mb", 0, *avail, 0);
        row("sys", "commit_mb", 0, *commit, 0);
        row("sys", "commit_limit_mb", 0, *limit, 0);
        // The installed memory, so the report can tell an upgrade within its period (D03 T01 §6).
        row("sys", "total_mb", 0, *total, 0);
    }
    PDH_FMT_COUNTERVALUE value{};
    if (PdhGetFormattedCounterValue(counter, PDH_FMT_LARGE, nullptr, &value) == ERROR_SUCCESS) {
        pages = value.largeValue;
        row("sys", "pages_in_per_sec", 0, value.largeValue, 0);
    }
    snap.memory = {{"available_mb", avail}, {"total_mb", total}, {"commit_mb", commit}, {"commit_limit_mb", limit}, {"pages_in_per_sec", pages}};
    for (const auto& [name, g] : repos) {
        row("repo", name, g.count, g.priv / MB, g.ws / MB);
        snap.repos.push_back({name, g.count, static_cast<int64_t>(g.priv / MB), static_cast<int64_t>(g.ws / MB)});
    }
    std::vector<std::pair<std::string, Group>> sorted(names.begin(), names.end());
    std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.second.priv > b.second.priv; });
    for (size_t i = 0; i < sorted.size() && i < 15; ++i) {
        row("proc", sorted[i].first, sorted[i].second.count, sorted[i].second.priv / MB, sorted[i].second.ws / MB);
        snap.processes.push_back({sorted[i].first, sorted[i].second.count, static_cast<int64_t>(sorted[i].second.priv / MB),
                                  static_cast<int64_t>(sorted[i].second.ws / MB)});
    }
    // The WSL VM as the host sees it, from this same process list: never a call into WSL, so it never starts the VM.
    dm::WslVm vm;
    for (const auto& [name, g] : names) {
        if (_stricmp(name.c_str(), "vmmemWSL") != 0 && _stricmp(name.c_str(), "vmmem") != 0) continue;
        vm.running = true;
        vm.processes += g.count;
        vm.private_mb += static_cast<int64_t>(g.priv / MB);
        vm.rss_mb += static_cast<int64_t>(g.ws / MB);
    }
    snap.wsl_vm = vm;

    fs::path file = log_dir() / (L"windows-" + std::wstring(ts.begin(), ts.begin() + 10) + L".csv");
    bool fresh = !fs::exists(file);
    std::ofstream f(file, std::ios::app | std::ios::binary);
    if (fresh) f << "ts,side,kind,name,count,private_mb,rss_mb\n";
    f << o.str();
    f.close();
    // A history row that couldn't be written (a full disk, a denied or held file) is said once per logger run and shown
    // in the snapshot, and sampling carries on, so the live view never hides that history is being lost (completion
    // review of D01 T01 §4).
    snap.history_written = !f.fail();
    static bool history_warned = false;
    if (!snap.history_written && !history_warned) {
        std::cerr << "[bosun] can't add this sample to " << narrow(file.wstring()) << " (error " << GetLastError()
                  << "): history is being lost, though sampling goes on\n";
        history_warned = true;
    }
    publish_snapshot(log_dir() / L"current-windows.json", dm::snapshot_json(snap));
}

void prune_logs(int keep_days) {
    std::string cutoff = date_days_ago(keep_days);
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(log_dir(), ec)) {
        std::string d = file_date(e.path());
        if (!d.empty() && d < cutoff) fs::remove(e.path(), ec);
    }
}

// --- bosun instances (D03 T02 §1) ------------------------------------------------------------------------------------
// Every agent and editor on Windows, and every job holding a slot (both sides'), as dm::instances_json writes them.

std::optional<uint64_t> process_start_of(ULONG_PTR pid) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
    if (!h) return std::nullopt;
    FILETIME created{}, exited{}, kernel{}, user{};
    std::optional<uint64_t> start;
    if (GetProcessTimes(h, &created, &exited, &kernel, &user)) start = (uint64_t{created.dwHighDateTime} << 32) | created.dwLowDateTime;
    CloseHandle(h);
    return start;
}

std::optional<std::string> utc_of_filetime(uint64_t value) {
    FILETIME ft{static_cast<DWORD>(value), static_cast<DWORD>(value >> 32)};
    SYSTEMTIME t{};
    if (!FileTimeToSystemTime(&ft, &t)) return std::nullopt;
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04u-%02u-%02uT%02u:%02u:%02uZ", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    return std::string(buf);
}

std::optional<std::string> read_small(const fs::path& path, std::string& why, bool& gone, size_t most);

// What status --json adds for the Claude Code mod (2026-12-19): which jobs the asking Claude Code session started, each
// holder's memory, and WSL's memory when Windows asks. Every figure is read, never guessed: what can't be read is null,
// and WSL's absence is said in guest_why. WSL is never asked through wsl.exe, which would start a stopped distro: its
// logger's own files in the log folder are read, and only while fresh (three of its 30 s samples).
void fill_status_extras(dm::StatusInput& in, const Options& o) {
    std::wstring id = env(L"CLAUDE_CODE_SESSION_ID");
    if (!id.empty() && dm::agent_session_ok(narrow(id))) in.agent_session = narrow(id);

    std::set<int64_t> windows_holders;
    for (const auto& s : in.records)
        if (s.record.kind == "holder" && s.record.side == "windows" && s.state != dm::RecordState::Stale) windows_holders.insert(s.record.pid);
    if (!windows_holders.empty()) {
        bool listed = false;
        auto procs = snapshot_processes(&listed);
        if (listed) {
            std::vector<dm::ProcInfo> infos;
            infos.reserve(procs.size());
            for (const auto& p : procs) {
                dm::ProcInfo info;
                info.pid = static_cast<int64_t>(p.pid);
                info.ppid = static_cast<int64_t>(p.ppid);
                info.name = p.name;
                info.private_kb = static_cast<int64_t>(p.private_bytes / 1024);
                infos.push_back(std::move(info));
            }
            in.windows_job_mb = dm::owned_memory(infos, dm::parents_of(infos), windows_holders);
        }
    }

    const int64_t fresh_s = 90;
    auto now = dm::utc_seconds(in.at);
    auto is_fresh = [&](const std::string& at) {
        auto then = dm::utc_seconds(at);
        return now && then && *now - *then <= fresh_s && *then - *now <= fresh_s;
    };
    fs::path logs = log_dir();
    std::string why;
    bool gone = false;
    std::error_code ec;
    for (fs::directory_iterator it(logs, ec), end; !ec && it != end; it.increment(ec)) {
        std::wstring name = it->path().filename().wstring();
        if (name.rfind(L"instances-wsl-", 0) != 0 || it->path().extension() != L".json") continue;
        auto text = read_small(it->path(), why, gone, 4 * 1024 * 1024);
        if (!text) continue;
        auto report = dm::parse_guest_jobs(*text);
        if (report && is_fresh(report->at)) in.guest_jobs.push_back(std::move(*report));
    }

    if (in.guest) {
        in.guest_source = "shim";
        in.guest_cpu_pct = o.guest_cpu_pct;
        if (o.guest_cpu_none) in.guest_cpu_why = "WSL's /proc/stat couldn't be read";
        else if (!o.guest_cpu_pct) in.guest_cpu_why = "this WSL shim is older than the CPU figure (wsl/install.sh puts in the new one)";
        return;
    }
    fs::path snapshot = logs / L"current-wsl.json";
    auto text = read_small(snapshot, why, gone, 1024 * 1024);
    if (!text) {
        in.guest_why = gone ? "WSL's logger has written no snapshot to " + narrow(logs.wstring()) + " (wsl/install.sh sets it up)" : why;
        return;
    }
    auto snap = dm::parse_guest_snapshot(*text);
    if (!snap) {
        in.guest_why = narrow(snapshot.wstring()) + " is not a snapshot";
        return;
    }
    if (!is_fresh(snap->at)) {
        in.guest_why = "WSL's last snapshot is from " + snap->at + ", so WSL is stopped or its logger is";
        return;
    }
    in.guest = dm::GuestFigures{snap->available_mb, snap->total_mb, o.min_guest_mb.value_or(0)};
    in.guest_source = "snapshot";
    in.guest_cpu_pct = snap->cpu_pct;
    if (!snap->cpu_given) in.guest_cpu_why = "WSL's logger is older than the CPU figure (wsl/install.sh puts in the new one)";
    // The logger says why itself; one that gives no why is older than the reason (review of 46b0ac8), and nothing more
    // than its missing figure can be told.
    else if (!snap->cpu_pct) in.guest_cpu_why = snap->cpu_why.empty() ? "WSL's logger gave no CPU figure for its last interval" : snap->cpu_why;
}

// A small file's text, or nothing with why. A file that went while it was read is `gone`, not a fault.
std::optional<std::string> read_small(const fs::path& path, std::string& why, bool& gone, size_t most = 64 * 1024) {
    gone = false;
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        std::error_code ec;
        gone = !fs::exists(path, ec) && !ec;
        why = narrow(path.wstring()) + " can't be read";
        return std::nullopt;
    }
    std::string text(most + 1, '\0');
    in.read(text.data(), static_cast<std::streamsize>(text.size()));
    text.resize(static_cast<size_t>(in.gcount()));
    if (text.size() > most) {
        why = narrow(path.wstring()) + " is larger than any such record";
        return std::nullopt;
    }
    return text;
}

// The JSON files in `dir`, or nothing when the folder exists and can't be listed. A missing folder is none.
std::optional<std::vector<fs::path>> json_files(const fs::path& dir, std::string& why) {
    std::vector<fs::path> out;
    std::error_code ec;
    if (!fs::exists(dir, ec)) {
        if (!ec) return out;
        why = narrow(dir.wstring()) + " can't be read (error " + std::to_string(ec.value()) + ")";
        return std::nullopt;
    }
    fs::directory_iterator it(dir, ec), end;
    if (ec) {
        why = narrow(dir.wstring()) + " can't be read (error " + std::to_string(ec.value()) + ")";
        return std::nullopt;
    }
    for (; it != end; it.increment(ec)) {
        if (ec) break;
        if (it->path().extension() == L".json") out.push_back(it->path());
    }
    if (ec) {
        why = narrow(dir.wstring()) + " can't be read (error " + std::to_string(ec.value()) + ")";
        return std::nullopt;
    }
    std::sort(out.begin(), out.end());
    return out;
}

// The program a command line runs, by its file name: what a job is called.
std::string job_name(const std::string& command) {
    std::string first;
    if (!command.empty() && command[0] == '"') {
        size_t end = command.find('"', 1);
        first = command.substr(1, end == std::string::npos ? std::string::npos : end - 1);
    } else {
        first = command.substr(0, command.find(' '));
    }
    size_t slash = first.find_last_of("/\\");
    return slash == std::string::npos ? first : first.substr(slash + 1);
}

// The WSL distros running now (`wsl.exe -l --running -q`), or nothing with why. Asking starts no distro, so a WSL
// window's repo is looked up only inside a distro that is already up (D03 T02 §4); the call is bounded to three seconds
// and ended with its tree on timeout. `BOSUN_WSL_EXE` names a stand-in for tests.
std::optional<std::set<std::string>> wsl_running_distros(std::string& why, std::string& said) {
    std::wstring exe = env(L"BOSUN_WSL_EXE");
    if (exe.empty()) exe = env(L"SystemRoot") + L"\\System32\\wsl.exe";
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE read = nullptr, write = nullptr;
    if (!CreatePipe(&read, &write, &sa, 0)) { why = "a pipe for wsl.exe can't be made"; return std::nullopt; }
    SetHandleInformation(read, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = write;
    si.hStdError = write;
    si.hStdInput = nullptr;
    PROCESS_INFORMATION pi{};
    std::wstring line = L"\"" + exe + L"\" -l --running -q";
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (job) SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
    BOOL started = CreateProcessW(exe.c_str(), line.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, nullptr, &si, &pi);
    CloseHandle(write);
    if (!started) {
        CloseHandle(read);
        if (job) CloseHandle(job);
        why = "wsl.exe can't be started (error " + std::to_string(GetLastError()) + ")";
        return std::nullopt;
    }
    if (job) AssignProcessToJobObject(job, pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    std::string bytes;
    std::atomic<bool> reading{true};
    std::thread reader([&] {
        char buf[4096];
        DWORD n = 0;
        while (ReadFile(read, buf, sizeof(buf), &n, nullptr) && n) {
            if (bytes.size() < 64 * 1024) bytes.append(buf, n);
        }
        reading = false;
    });
    DWORD waited = WaitForSingleObject(pi.hProcess, 3000);
    DWORD code = 1;
    if (waited != WAIT_OBJECT_0) {
        if (job) TerminateJobObject(job, 1);
        else TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 1000);
    } else {
        GetExitCodeProcess(pi.hProcess, &code);
    }
    CloseHandle(pi.hProcess);
    if (job) CloseHandle(job);  // ends anything it left behind
    CancelIoEx(read, nullptr);
    reader.join();
    CloseHandle(read);
    if (waited != WAIT_OBJECT_0) { why = "wsl.exe -l --running took longer than 3 s"; return std::nullopt; }
    // It writes UTF-16 when its output is a pipe. With none running it says so in a sentence and exits non-zero: a line
    // with a space is never a distro's name (WSL refuses one), so that is an empty set.
    std::set<std::string> out;
    std::wstring text;
    if (bytes.size() >= 2 && bytes.size() % 2 == 0 && bytes[1] == '\0') text.assign(reinterpret_cast<const wchar_t*>(bytes.data()), bytes.size() / 2);
    else text = widen(bytes);
    std::wstring name;
    for (wchar_t c : text + L"\n") {
        if (c == L'\r' || c == L'\n') {
            if (!name.empty() && name.find(L' ') == std::wstring::npos) out.insert(narrow(name));
            name.clear();
        } else if (c != 0xFEFF) {
            name.push_back(c);
        }
    }
    // Only a clean list allows a share to be read (round 1): wsl.exe ended well, and every line it wrote is a distro's name.
    bool clean = code == 0;
    {
        std::wstring row;
        for (wchar_t c : text + L"\n") {
            if (c == L'\r' || c == L'\n') {
                if (!row.empty() && !dm::distro_name_ok(narrow(row))) clean = false;
                row.clear();
            } else if (c != 0xFEFF) {
                row.push_back(c);
            }
        }
    }
    if (!clean) out.clear();
    if (out.empty()) {
        // Nothing named: what it said, and how it ended, for the rows that are not looked up (D03 T02 §7).
        std::string words = narrow(text);
        words.erase(std::remove(words.begin(), words.end(), '\r'), words.end());
        std::replace(words.begin(), words.end(), '\n', ' ');
        while (!words.empty() && words.back() == ' ') words.pop_back();
        if (words.size() > 200) {
            size_t cut = 200;
            while (cut > 0 && (static_cast<unsigned char>(words[cut]) & 0xC0) == 0x80) --cut;  // never inside a character
            words = words.substr(0, cut) + "...";
        }
        said = (words.empty() ? std::string("nothing") : "'" + words + "'") + ", exit " + std::to_string(code);
    }
    return out;
}

// The WSL distros this user has, as WSL spells their names, from HKCU\...\Lxss (read, nothing started), keyed by the
// name in lower case: a distro's name is compared without case, and VS Code writes it lowercased.
std::map<std::string, std::string> wsl_distro_names() {
    std::map<std::string, std::string> names;
    HKEY lxss = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Lxss", 0, KEY_READ, &lxss) != ERROR_SUCCESS) return names;
    for (DWORD k = 0; k < 256; ++k) {
        wchar_t sub[128];
        DWORD len = 128;
        if (RegEnumKeyExW(lxss, k, sub, &len, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
        wchar_t name[256];
        DWORD bytes = sizeof(name);
        if (RegGetValueW(lxss, sub, L"DistributionName", RRF_RT_REG_SZ, nullptr, name, &bytes) != ERROR_SUCCESS) continue;
        std::string spelled = narrow(name);
        std::string lower = spelled;
        std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        names[lower] = spelled;
    }
    RegCloseKey(lxss);
    return names;
}

int cmd_instances(const Options& o) {
    bool listed = false;
    auto procs = snapshot_processes(&listed);
    if (!listed) {
        std::cerr << "[bosun] the process list can't be taken (NtQuerySystemInformation failed), so no instance can be named\n";
        return 2;
    }
    dm::InstancesDoc doc;
    doc.side = "windows";
    doc.at = utc_now();

    std::vector<dm::ProcInfo> infos;
    infos.reserve(procs.size());
    for (const auto& p : procs) {
        dm::ProcInfo info;
        info.pid = static_cast<int64_t>(p.pid);
        info.ppid = static_cast<int64_t>(p.ppid);
        info.name = p.name;
        info.private_kb = static_cast<int64_t>(p.private_bytes / 1024);
        info.start = process_start_of(p.pid);
        if (info.start) info.started_at = utc_of_filetime(*info.start);
        infos.push_back(std::move(info));
    }
    auto parent = dm::parents_of(infos);
    auto agents = dm::instance_roots(infos, parent);

    // The jobs holding slots, from the queue's records: both sides', since the queue is one, kept here. Those in a lane of
    // their own are listed with them.
    RecordsPass pass = sweep_records(o);
    if (o.ns == L"Bosun")
        for (const auto& queue : [&] { auto all = o.lanes; all.push_back(o.ns); return all; }()) {
            if (queue == o.queue()) continue;
            Options other = o;
            other.lane = queue;
            RecordsPass more = sweep_records(other);
            pass.readable = pass.readable && more.readable;
            pass.skipped += more.skipped;
            pass.seen.insert(pass.seen.end(), more.seen.begin(), more.seen.end());
        }
    if (!pass.readable) doc.problems.push_back({"queue-records", narrow(records_dir(o).wstring()) + " can't be read, so no job can be named"});
    else if (pass.skipped) doc.problems.push_back({"queue-records", std::to_string(pass.skipped) + " of the queue's records couldn't be read"});
    std::vector<dm::SlotRecord> holders;
    for (const auto& seen : pass.seen)
        if (seen.record.kind == "holder" && seen.state != dm::RecordState::Stale) holders.push_back(seen.record);
    std::set<int64_t> roots = agents;
    for (const auto& h : holders) roots.insert(h.pid);
    auto memory = dm::owned_memory(infos, parent, roots);

    // Claude Code's session records, by process.
    std::map<int64_t, dm::SessionRecord> sessions;
    std::string why;
    fs::path session_dir = fs::path(env(L"USERPROFILE")) / L".claude" / L"sessions";
    if (auto files = json_files(session_dir, why)) {
        for (const auto& file : *files) {
            bool gone = false;
            auto text = read_small(file, why, gone);
            if (!text) {
                if (!gone) doc.problems.push_back({"sessions", why});
                continue;
            }
            auto record = dm::parse_session_record(*text);
            if (!record) doc.problems.push_back({"sessions", narrow(file.wstring()) + " is not a session record"});
            else sessions[record->pid] = *record;
        }
    } else {
        doc.problems.push_back({"sessions", why});
    }

    std::map<int64_t, const dm::ProcInfo*> by_pid;
    for (const auto& info : infos) by_pid[info.pid] = &info;
    // Every repo lookup of this scan ends within 4 s, so the panel's 20 s wait is never spent on one folder.
    RepoLookup lookup;
    lookup.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);

    // The window reporter's records (D03 T02 §4), live ones by the editor process they name. A stale record (its host
    // gone, or a reused id) is said and left for the reporter, which clears its own.
    std::map<int64_t, std::vector<dm::EditorWindow>> windows_of;
    bool windows_readable = true;
    fs::path windows_dir = fs::path(env(L"LOCALAPPDATA")) / L"Bosun" / L"editor-windows";
    if (auto files = json_files(windows_dir, why)) {
        for (const auto& file : *files) {
            bool gone = false;
            // A record of a generated workspace of hundreds of roots runs past 64 KiB (completion review): 4 MiB is
            // thousands of long URIs, and still a bound.
            auto text = read_small(file, why, gone, 4 * 1024 * 1024);
            if (!text) {
                if (!gone) doc.problems.push_back({"editor-windows", why});
                continue;
            }
            std::string bad;
            auto record = dm::parse_editor_window(*text, bad);
            if (!record) doc.problems.push_back({"editor-windows", narrow(file.wstring()) + " is not a window record: " + bad});
            else if (!dm::editor_window_live(*record, by_pid, parent))
                doc.problems.push_back({"editor-windows", narrow(file.wstring()) + " is stale: its window's extension host " + std::to_string(record->host_pid) + " is gone"});
            else windows_of[record->main_pid].push_back(std::move(*record));
        }
    } else {
        windows_readable = false;
        doc.problems.push_back({"editor-windows", why});
    }
    std::optional<std::set<std::string>> running_distros;
    bool asked_distros = false;
    std::optional<std::map<std::string, std::string>> distro_names;  // read when a WSL window is first met
    auto distro_name = [&](const std::string& written) {
        if (!distro_names) distro_names = wsl_distro_names();
        std::string lower = written;
        std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        auto found = distro_names->find(lower);
        return found == distro_names->end() ? written : found->second;
    };
    std::string distros_said;  // what wsl.exe said when it named no distro (D03 T02 §7)
    // BOSUN_WSL_SHARE names another share root, for tests.
    std::wstring root_share = env(L"BOSUN_WSL_SHARE");
    if (root_share.empty()) root_share = L"\\\\wsl.localhost";
    // Only a list that names the distro lets its share be read (D03 T02 §7): anything else, nothing running or wsl.exe
    // failing or answering what is not a list, is the row's reason, with wsl.exe's own words, and never wakes a distro.
    auto not_running = [&](const std::string& distro) -> std::optional<std::string> {
        if (!asked_distros) {
            asked_distros = true;
            running_distros = running_distros_now(distros_said);
        }
        if (running_distros && running_distros->count(distro)) return std::nullopt;
        return "its repo is not looked up: " + distro + " was not seen running" +
               (distros_said.empty() ? std::string() : " (wsl.exe: " + distros_said + ")");
    };
    // A Windows process's folder in a distro's share is asked through that gate first (round 4 of D03 T02 §7): a probe
    // there would start a distro that was shut down. The share is \\wsl.localhost, \\wsl$, or the test's root.
    auto share_distro = [&](const std::wstring& dir) -> std::optional<std::string> {
        if (auto name = wsl_share_distro(dir)) return distro_name(*name);  // WSL's own spelling
        return std::nullopt;
    };
    auto repo_of_dir = [&](const std::wstring& dir) -> dm::RepoAnswer {
        if (auto distro = share_distro(dir))
            if (auto why = not_running(*distro)) return {std::nullopt, *why};
        return repo_bounded(dir, lookup);
    };
    auto repo_of_root = [&](const dm::EditorRoot& root) -> dm::RepoAnswer {
        if (root.location == "windows") return repo_of_dir(widen(root.path));
        if (auto why = not_running(*root.distro)) return {std::nullopt, *why};
        // Through the distro's share, on a thread of its own under the scan's deadline, as a network folder is: a guest
        // folder on a mount that stopped answering costs that window its repo, never the scan (completion review).
        std::wstring share = root_share + L"\\" + widen(*root.distro);
        std::string guest_path = root.path;
        // A Linux name may hold a backslash, which a Windows path through the share reads as a separator: such a folder
        // can't be read there, and is never taken for another one (round 2).
        if (guest_path.find('\\') != std::string::npos)
            return {std::nullopt, guest_path + " can't be looked up through the distro's share: its name holds a backslash"};
        return lookup_bounded(share + widen(guest_path), lookup, [share, guest_path] {
            return dm::repo_walk(guest_path, [&](const std::string& d) -> dm::GitProbe {
                std::wstring guest = widen(d);
                std::replace(guest.begin(), guest.end(), L'/', L'\\');
                return git_probe_at(fs::path(share + guest) / L".git");
            }, false);
        });
    };
    std::map<std::string, std::vector<dm::ReviewMark>> marks_by_repo;  // read once per repo
    const double now_s = static_cast<double>(epoch_ms()) / 1000;
    auto marks_of = [&](const std::string& repo) -> const std::vector<dm::ReviewMark>& {
        auto found = marks_by_repo.find(repo);
        if (found != marks_by_repo.end()) return found->second;
        auto& marks = marks_by_repo[repo];
        fs::path dir = fs::path(widen(repo)) / L"build" / L"review-in-flight";
        // The folder's files are read on a thread of their own under the scan's deadline, as its repo was (round 9 of
        // D03 T02 §7): a build folder on a mount that stopped answering costs that repo its marks, never the scan.
        struct Read {
            std::optional<std::string> listing_why;
            // Each file parsed as it is read (round 12): a mark's fields, or why it is none, never a folder of bodies held.
            std::vector<std::tuple<fs::path, std::optional<dm::ReviewMark>, std::optional<double>, std::string>> files;  // mark, deadline, why
        };
        auto box = std::make_shared<std::promise<Read>>();
        auto ready = box->get_future();
        // Its links are followed by hand first, as a .git probe's are (round 10): a build folder linked into a stopped
        // distro's share is never read, so the scan can't start that distro.
        // The gate itself runs on the worker too (round 11): following a link onto a share that stopped answering is a
        // look like any other, and the scan thread never waits on one past its deadline.
        bool started = std::chrono::steady_clock::now() < lookup.deadline;
        if (started) {
            try {
                std::thread([dir, box] {
                    Read r;
                    try {
                    if (auto why = links_stay_off_stopped_shares(dir)) {
                        r.listing_why = narrow(dir.wstring()) + " is not read: " + *why;
                        box->set_value(std::move(r));
                        return;
                    }
                    std::string listing;
                    auto files = json_files(dir, listing);
                    if (!files) {
                        r.listing_why = listing;
                    } else {
                        for (const auto& file : *files) {
                            // Each mark file through the gate too (round 11): a file link into a stopped distro's share.
                            if (auto why = links_stay_off_stopped_shares(file)) {
                                r.files.emplace_back(file, std::nullopt, std::nullopt, narrow(file.wstring()) + " is not read: " + *why);
                                continue;
                            }
                            bool gone = false;
                            std::string unread;
                            auto text = read_small(file, unread, gone);
                            if (!text) {
                                if (!gone) r.files.emplace_back(file, std::nullopt, std::nullopt, std::move(unread));
                                continue;
                            }
                            auto obj = dm::parse_flat_object(*text);
                            auto pid = obj ? obj->find("pid") : decltype(obj->find("pid")){};
                            auto deadline = obj ? obj->find("deadline") : decltype(obj->find("deadline")){};
                            if (!obj || pid == obj->end() || pid->second.kind != dm::FlatValue::Integer || pid->second.negative || deadline == obj->end() ||
                                (deadline->second.kind != dm::FlatValue::Integer && deadline->second.kind != dm::FlatValue::Decimal)) {
                                r.files.emplace_back(file, std::nullopt, std::nullopt, narrow(file.wstring()) + " is not a review mark");
                                continue;
                            }
                            dm::ReviewMark mark;
                            mark.pid = pid->second.number;
                            auto reviewer = obj->find("reviewer");
                            mark.reviewer = reviewer != obj->end() && reviewer->second.kind == dm::FlatValue::String ? reviewer->second.text : "a reviewer";
                            r.files.emplace_back(file, std::move(mark), deadline->second.decimal, std::string());
                        }
                    }
                    } catch (const std::exception& e) {
                        // Out of memory or the like: that folder's reason, never the scanner's end (round 12).
                        r = Read{};
                        r.listing_why = narrow(dir.wstring()) + " could not be read: " + e.what();
                    }
                    box->set_value(std::move(r));
                }).detach();
            } catch (const std::system_error&) {
                started = false;
            }
        }
        if (!started || ready.wait_until(lookup.deadline) != std::future_status::ready) {
            doc.problems.push_back({"review-marks", narrow(dir.wstring()) + " did not answer within the scan's time, so its review marks are not read"});
            return marks;
        }
        Read read = ready.get();
        if (read.listing_why) {
            doc.problems.push_back({"review-marks", *read.listing_why});
            return marks;
        }
        for (auto& [file, mark, deadline, why] : read.files) {
            if (!mark) {
                doc.problems.push_back({"review-marks", why});
                continue;
            }
            mark->live = *deadline >= now_s && probe_process(mark->pid).what == dm::ProbeAnswer::Running;
            marks.push_back(*mark);
        }
        return marks;
    };

    for (int64_t pid : agents) {
        const dm::ProcInfo& p = *by_pid[pid];
        dm::Instance i;
        i.side = "windows";
        i.kind = dm::instance_kind(p.name);
        i.name = p.name;
        i.pid = pid;
        std::wstring dir = process_cwd(static_cast<ULONG_PTR>(pid));
        if (dir.empty()) {
            ++doc.unreadable;  // another user's process, or one that went: its folder can't be read
            i.repo_why = "its folder can't be read, so its repo can't be told";  // on its row too (round 9)
        } else {
            if (dir.size() > 3 && (dir.back() == L'\\' || dir.back() == L'/')) dir.pop_back();
            i.cwd = narrow(dir);
            auto answer = repo_of_dir(dir);
            i.repo = answer.repo;
            i.repo_why = answer.why;
        }
        i.private_mb = memory[pid];
        if (p.start) i.started_at = utc_of_filetime(*p.start);
        const dm::ReviewMark* under = nullptr;
        if (i.repo) {
            const auto& marks = marks_of(*i.repo);
            std::set<int64_t> mark_pids;
            for (const auto& m : marks) mark_pids.insert(m.pid);
            int64_t found = dm::first_root(pid, parent, mark_pids);
            for (const auto& m : marks)
                if (found && m.pid == found && (!under || (m.live && !under->live))) under = &m;
        }
        auto session = sessions.find(pid);
        dm::instance_state(i, nullptr, under, session == sessions.end() ? nullptr : &session->second, p.start);
        if (i.kind == "code") {
            // An editor goes in every repo it has open, by its windows' records; with none it keeps the folder it was
            // started in, marked so (D03 T02 §4). Its open windows are counted against its records either way: a window
            // in a profile without the reporter writes none, and would be missing without a word (D03 T02 §5).
            size_t windows = 0;
            bool untold = false;
            for (const auto& other : infos) {
                if (other.ppid != pid || parent[other.pid] != pid || dm::instance_kind(other.name) != "code") continue;
                auto line = process_command_line(static_cast<ULONG_PTR>(other.pid));
                if (!line) untold = true;
                else if (dm::is_editor_window(narrow(*line))) ++windows;
            }
            std::string who = p.name + " " + std::to_string(pid);
            auto found = windows_of.find(pid);
            size_t placed = found == windows_of.end() ? 0 : found->second.size();
            if (found != windows_of.end()) {
                for (auto& row : dm::editor_rows(i, found->second, repo_of_root, doc.problems, distro_name)) doc.instances.push_back(std::move(row));
            } else {
                i.placed_by = "launch";
            }
            // The way to place them, for this editor alone; when its own command line can't be read, the editor it
            // names can't be told, so no command is offered rather than one for another editor (completion review).
            auto own = process_command_line(static_cast<ULONG_PTR>(pid));
            std::string way = own ? dm::editor_install_command(narrow(*own), editor_cli(static_cast<ULONG_PTR>(pid)))
                                  : "its command line could not be read, so the way to place them can't be named";
            if (!windows_readable) {
                // The records could not be read (said under editor-windows): nothing here is known to lack a reporter.
            } else if (untold) {
                doc.problems.push_back({"editor-coverage", who + ": a window process's command line could not be read, so how many of its windows are placed can't be told"});
            } else if (placed == 0) {
                doc.problems.push_back({"editor-coverage", who + " has no window record" + (windows ? " for any of its " + std::to_string(windows) + " windows" : std::string()) +
                                                              ", so it is placed by the folder it was started in: " + way});
            } else if (windows > placed) {
                doc.problems.push_back({"editor-coverage", who + " has " + std::to_string(windows - placed) + " of its " + std::to_string(windows) +
                                                              " windows not placed (a profile without the reporter, or one made since): " + way});
            }
            if (found != windows_of.end()) continue;
        }
        doc.instances.push_back(std::move(i));
    }
    for (const auto& h : holders) {
        dm::Instance i;
        i.side = h.side;
        i.kind = "job";
        i.name = job_name(h.command);
        i.pid = h.pid;
        i.repo = h.repo;
        i.slot = h.slot;
        i.command = h.command;
        i.guest_pid = h.guest_pid;
        i.guest_distro = h.guest_distro;
        i.started_at = h.command_started_at;
        if (h.side == "windows") {
            // A Windows job's folder is its `bosun run`'s, read as an agent's is (round 2); a WSL job's is WSL's to say.
            i.private_mb = memory[h.pid];
            std::wstring dir = process_cwd(static_cast<ULONG_PTR>(h.pid));
            if (dir.empty()) {
                ++doc.unreadable;
                // The holder's own repo stands (its walk stops at any failure); with none, the row says why (round 11).
                if (!i.repo) i.repo_why = "its folder can't be read, so its repo can't be told";
            } else {
                if (dir.size() > 3 && (dir.back() == L'\\' || dir.back() == L'/')) dir.pop_back();
                i.cwd = narrow(dir);
                // Its repo too, read as an agent's is, with why when it can't be told (round 4 of D03 T02 §7).
                auto answer = repo_of_dir(dir);
                i.repo = answer.repo;
                i.repo_why = answer.why;
            }
        }
        dm::instance_state(i, &h, nullptr, nullptr, std::nullopt);
        doc.instances.push_back(std::move(i));
    }
    for (const auto& dir : lookup.late)
        doc.problems.push_back({"processes", narrow(dir) + " did not answer within the scan's time, so its repo is not named"});
    std::sort(doc.instances.begin(), doc.instances.end(), [](const dm::Instance& a, const dm::Instance& b) {
        return std::tie(a.repo, a.kind, a.pid, a.window) < std::tie(b.repo, b.kind, b.pid, b.window);
    });
    std::cout << (o.json ? dm::instances_json(doc) + "\n" : dm::instances_text(doc));
    return 0;
}

int cmd_log(const Options& o) {
    HANDLE single = CreateMutexW(nullptr, TRUE, L"Local\\Bosun.Logger");
    if (!o.once && GetLastError() == ERROR_ALREADY_EXISTS) return 0;  // One logger per session.
    PDH_HQUERY q = nullptr;
    PDH_HCOUNTER c = nullptr;
    PdhOpenQueryW(nullptr, 0, &q);
    PdhAddEnglishCounterW(q, L"\\Memory\\Pages Input/sec", 0, &c);
    PdhCollectQueryData(q);
    if (o.once) Sleep(1000);  // A rate counter needs two readings.
    std::unordered_map<std::wstring, std::string> cache;
    int since_prune = INT_MAX / 2;
    for (;;) {
        PdhCollectQueryData(q);
        write_sample(c, cache, o.interval_s);
        if (o.once) {
            prune_logs(14);  // one sample still keeps the folder to its retention
            break;
        }
        since_prune += o.interval_s;
        if (since_prune >= 3600) {
            prune_logs(14);
            cache.clear();  // Repos get created and deleted during long runs.
            since_prune = 0;
        }
        Sleep(o.interval_s * 1000);
    }
    PdhCloseQuery(q);
    if (single) CloseHandle(single);
    return 0;
}

int64_t now_epoch_s() {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    uint64_t t = (uint64_t{ft.dwHighDateTime} << 32) | ft.dwLowDateTime;
    return static_cast<int64_t>(t / 10000000ULL) - 11644473600LL;  // FILETIME counts 100 ns from 1601
}

// History over the last --days times 24 hours (D01 T01 §4): memory from the .csv logs, builds from the job logs, each
// sample filtered by its own time, and what couldn't be read said, so a partial history never reads as a whole one.
int cmd_report(const Options& o) {
    int64_t now = now_epoch_s();
    std::string since = dm::utc_stamp(now - int64_t{o.days} * 86400);  // YYYY-MM-DDTHH:MM:SSZ
    std::string since_row = since.substr(0, 19);                       // as the CSV rows write it
    // The day before too: the WSL OOM counter's baseline is its last sample before the period (D03 T01 §6).
    std::string since_date = dm::utc_stamp(now - int64_t{o.days} * 86400 - 86400).substr(0, 10);
    std::vector<dm::Row> rows;
    std::vector<dm::JobLine> jobs;
    dm::ReadStatus read;
    std::error_code ec;
    fs::path dir = log_dir();
    fs::directory_iterator it(dir, ec), end;
    if (ec) read.complete = false;
    for (; !ec && it != end; it.increment(ec)) {
        const fs::path& path = it->path();
        std::string d = file_date(path);
        if (d.empty() || d < since_date) continue;
        bool csv = path.extension() == L".csv";
        bool job_log = path.extension() == L".jsonl" && path.filename().wstring().rfind(L"jobs-", 0) == 0;
        if (!csv && !job_log) continue;
        ++read.files;
        std::ifstream f(path, std::ios::binary);
        if (!f) {
            read.complete = false;
            ++read.unreadable_files;
            continue;
        }
        std::string line;
        while (std::getline(f, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty()) continue;
            if (csv) {
                if (line.rfind("ts,", 0) == 0) continue;  // the header
                if (auto r = dm::parse_row(line)) rows.push_back(std::move(*r));
                else ++read.rejected_rows;
            } else if (auto j = dm::parse_job_line(line)) {
                jobs.push_back(std::move(*j));
            } else {
                ++read.rejected_rows;
            }
        }
        if (f.bad()) {
            read.complete = false;
            ++read.unreadable_files;
        }
    }
    if (ec) read.complete = false;  // a listing that failed part way ends the loop early
    dm::Report report = dm::aggregate(rows, o.report_low_mb, since_row);
    if (o.json) {
        std::cout << dm::report_json(report, dm::build_overlap(jobs, now - int64_t{o.days} * 86400), read, dm::utc_stamp(now), since, o.days, o.report_low_mb) << "\n";
        return 0;
    }
    std::cout << dm::render(report, o.report_low_mb);
    return 0;
}

}  // namespace


// --- One config file for queue limits (D01 T01 §5) ---

fs::path config_path() { return fs::path(env(L"LOCALAPPDATA")) / L"Bosun" / L"config.json"; }

struct LoadedConfig {
    bool exists = false, readable = true;
    dm::ConfigFile file;
};

LoadedConfig load_config() {
    LoadedConfig c;
    std::error_code ec;
    fs::path path = config_path();
    c.exists = fs::exists(path, ec);
    if (ec) {  // can't tell whether it is there (a folder denied, say): unreadable, so it is said and never overwritten
        c.exists = true;
        c.readable = false;
        return c;
    }
    if (!c.exists) return c;
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        c.readable = false;
        return c;
    }
    // At most 64 KB is read (round 1): the four limits take a few hundred bytes, and a file of any size would otherwise
    // be loaded whole before every command, so a huge one is refused whole, as a damaged one is.
    constexpr auto kMaxConfig = static_cast<std::streamsize>(dm::kMaxConfigBytes);
    std::string text(static_cast<size_t>(kMaxConfig) + 1, '\0');
    in.read(text.data(), kMaxConfig + 1);
    if (in.bad()) {
        c.readable = false;
        return c;
    }
    text.resize(static_cast<size_t>(in.gcount()));
    if (static_cast<std::streamsize>(text.size()) > kMaxConfig) {
        c.file.valid = false;
        c.file.error = "larger than 64 KB, far past what its limits take";
        return c;
    }
    c.file = dm::parse_config(text);
    return c;
}

std::optional<std::string> env_text(const char* name) {
    std::wstring v = env(widen(name).c_str());
    if (v.empty()) return std::nullopt;
    return narrow(v);
}

std::optional<uint64_t> saved_value(const LoadedConfig& c, const char* key) {
    if (!c.exists || !c.readable || !c.file.valid) return std::nullopt;
    auto it = c.file.values.find(key);
    return it == c.file.values.end() ? std::nullopt : std::optional<uint64_t>(it->second);
}

// The four limits for this command: flag, then variable, then config.json, then default. What was ignored is said once
// on stderr, and the command runs on the fallbacks, so a damaged file never stops a build.
void apply_limits(Options& o) {
    LoadedConfig c = load_config();
    std::string where = narrow(config_path().wstring());
    std::map<std::string, dm::ResolvedLimit> resolved;
    for (const auto& spec : dm::limit_specs()) {
        auto flag = o.limit_flags.find(spec.key);
        dm::ResolvedLimit r = dm::resolve_limit(spec, flag == o.limit_flags.end() ? std::nullopt : std::optional<uint64_t>(flag->second),
                                                env_text(spec.env), saved_value(c, spec.key));
        if (!r.env_error.empty()) std::cerr << "[bosun] ignoring " << r.env_error << ", so " << spec.key << " is " << r.value << " from the " << r.source << "\n";
        std::string key = spec.key;
        if (key == "slots") o.slots = static_cast<int>(r.value);
        else if (key == "min_avail_mb") o.min_avail_mb = r.value;
        else if (key == "max_wait_s") o.max_wait_s = r.value;
        else if (key == "min_guest_mb") o.min_guest_mb = r.value;
        resolved[key] = r;
    }
    // A repo with a lane of its own takes its place there, one job at a time; another queue named with --ns is left alone.
    // A lane named so (`status --ns Bosun.OS`) is the same lane, with its one slot.
    if (c.exists && c.readable && c.file.valid)
        for (const auto& [key, v] : c.file.unknown) {
            if (key != "lanes" || v.kind != dm::FlatValue::String) continue;
            for (const auto& name : dm::lane_names(v.text)) o.lanes.push_back(L"Bosun." + widen(name));
            if (std::find(o.lanes.begin(), o.lanes.end(), o.ns) != o.lanes.end()) o.lane = std::exchange(o.ns, L"Bosun");
            else if (o.ns == L"Bosun")
                if (auto lane = dm::lane_for(job_repo(o), env_text("BOSUN_LANE"), v.text)) o.lane = L"Bosun." + widen(*lane);
            if (!o.lane.empty()) o.slots = 1;
        }
    // Said after the limits are resolved, so each warning names what the command runs on instead (round 5).
    auto in_use = [&](const std::string& key) {
        const dm::ResolvedLimit& r = resolved.at(key);
        return key + " uses " + std::to_string(r.value) + " from the " + r.source;
    };
    std::string all;
    for (const auto& spec : dm::limit_specs()) all += (all.empty() ? "" : ", ") + in_use(spec.key);
    if (c.exists && !c.readable) std::cerr << "[bosun] ignoring " << where << ": it can't be read; " << all << "\n";
    else if (c.exists && !c.file.valid) std::cerr << "[bosun] ignoring " << where << ": " << c.file.error << "; " << all << "\n";
    for (const auto& [key, why] : c.file.refused) std::cerr << "[bosun] ignoring " << key << " in " << where << ": it " << why << "; " << in_use(key) << "\n";
}

// config.json replaced whole, under a mutex so two writers can't lose each other's change: 0 saved, 74 it couldn't be
// (said in `error`), the old file kept and no temporary file left.
int write_config(const dm::ConfigFile& f, std::string& error) {
    fs::path path = config_path();
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    if (ec) {
        error = "can't make " + narrow(path.parent_path().wstring()) + " (" + ec.message() + ")";
        return 74;
    }
    fs::path temp = path;
    temp += L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp";
    std::string text = dm::config_json(f);
    if (text.size() > dm::kMaxConfigBytes) {
        error = "the saved file would be larger than 64 KB, more than it may hold, so " + narrow(path.wstring()) + " is unchanged";
        return 74;
    }
    bool ok;
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        ok = static_cast<bool>(out.flush());
    }
    DWORD code = ok ? 0 : GetLastError();
    if (!ok) {  // the temporary file couldn't be made or written (a folder denied, a full disk): nothing was replaced
        fs::remove(temp, ec);
        error = "can't write a temporary file beside " + narrow(path.wstring()) + " (error " + std::to_string(code) + "); it is unchanged";
        return 74;
    }
    for (int attempt = 0; ok; ++attempt) {
        if (posix_replace(temp, path)) return 0;
        if (MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return 0;
        code = GetLastError();
        if ((code != ERROR_SHARING_VIOLATION && code != ERROR_ACCESS_DENIED) || attempt == 20) ok = false;
        else Sleep(50);
    }
    fs::remove(temp, ec);
    error = "can't replace " + narrow(path.wstring()) + " (error " + std::to_string(code) + "); it is unchanged";
    return 74;
}

void config_reply(bool json, bool ok, const std::string& key, const std::string& message, std::optional<uint64_t> saved = std::nullopt) {
    if (json) {
        std::cout << "{\"schema_version\":1,\"ok\":" << (ok ? "true" : "false") << ",\"key\":\"" << dm::json_escape(key) << "\"";
        if (ok) {
            std::cout << ",\"saved\":";
            if (saved) std::cout << *saved;
            else std::cout << "null";
        } else {
            std::cout << ",\"error\":\"" << dm::json_escape(message) << "\"";
        }
        std::cout << "}\n";
    } else if (ok) {
        std::cout << message << "\n";
    } else {
        std::cerr << "[bosun] " << message << "\n";
    }
}

// bosun config get [<key>...] [--json] | set <key> <value> [--json] | unset <key> [--json]
int cmd_config(const std::vector<std::wstring>& rest) {
    bool json = false;
    std::vector<std::string> words;
    for (const auto& a : rest) {
        if (a == L"--json") json = true;
        else words.push_back(narrow(a));
    }
    if (words.empty()) {
        std::cerr << "usage: bosun config get [<key>...] [--json] | set <key> <value> [--json] | unset <key> [--json]\n";
        return 64;
    }
    const std::string verb = words[0];
    if (verb == "get") {
        LoadedConfig c = load_config();
        std::vector<const dm::LimitSpec*> asked;
        for (size_t i = 1; i < words.size(); ++i) {
            const dm::LimitSpec* spec = dm::find_limit(words[i]);
            if (!spec) {
                config_reply(json, false, words[i], "no limit named " + words[i]);
                return 64;
            }
            asked.push_back(spec);
        }
        if (!json) {
            if (asked.empty())
                for (const auto& spec : dm::limit_specs()) asked.push_back(&spec);
            for (const auto* spec : asked) {
                dm::ResolvedLimit r = dm::resolve_limit(*spec, std::nullopt, env_text(spec->env), saved_value(c, spec->key));
                if (!r.env_error.empty()) std::cerr << "[bosun] ignoring " << r.env_error << ", so " << spec->key << " is " << r.value << " from the " << r.source << "\n";
                std::cout << spec->key << "=" << r.value << "\n";
            }
            return 0;
        }
        std::ostringstream o;
        o << "{\"schema_version\":1,\"path\":\"" << dm::json_escape(narrow(config_path().wstring())) << "\",\"exists\":" << (c.exists ? "true" : "false")
          << ",\"readable\":" << (c.readable ? "true" : "false") << ",\"valid\":" << (c.exists && c.readable && !c.file.valid ? "false" : "true") << ",\"error\":";
        if (c.exists && !c.readable) o << "\"it can't be read\"";
        else if (c.exists && !c.file.valid) o << "\"" << dm::json_escape(c.file.error) << "\"";
        else o << "null";
        o << ",\"refused\":[";
        for (size_t i = 0; i < c.file.refused.size(); ++i)
            o << (i ? "," : "") << "{\"key\":\"" << dm::json_escape(c.file.refused[i].first) << "\",\"error\":\"" << dm::json_escape(c.file.refused[i].second) << "\"}";
        o << "],\"limits\":{";
        bool first = true;
        for (const auto& spec : dm::limit_specs()) {
            auto saved = saved_value(c, spec.key);
            dm::ResolvedLimit r = dm::resolve_limit(spec, std::nullopt, env_text(spec.env), saved);
            o << (first ? "" : ",") << "\"" << spec.key << "\":{\"value\":" << r.value << ",\"source\":\"" << r.source << "\",\"saved\":";
            if (saved) o << *saved;
            else o << "null";
            o << ",\"min\":" << spec.min << ",\"max\":" << spec.max << ",\"default\":" << spec.fallback << ",\"variable\":\"" << spec.env
              << "\",\"variable_error\":";
            if (r.env_error.empty()) o << "null";
            else o << "\"" << dm::json_escape(r.env_error) << "\"";
            o << "}";
            first = false;
        }
        o << "}}";
        std::cout << o.str() << "\n";
        return 0;
    }
    if (verb != "set" && verb != "unset") {
        std::cerr << "[bosun] config takes get, set or unset\n";
        return 64;
    }
    const std::string key = words.size() > 1 ? words[1] : "";
    const dm::LimitSpec* spec = dm::find_limit(key);
    if (!spec || words.size() != (verb == "set" ? 3u : 2u)) {
        config_reply(json, false, key, spec ? "usage: bosun config " + verb + " <key>" + (verb == "set" ? " <value>" : "") : "no limit named " + key);
        return 64;
    }
    std::optional<uint64_t> value;
    if (verb == "set") {
        value = dm::parse_count(words[2], spec->min, spec->max);
        if (!value) {
            config_reply(json, false, key, key + " must be " + dm::limit_range(*spec));
            return 64;
        }
    }
    // One writer at a time: the read, the change and the replace happen under this mutex.
    // Only a writer that holds it goes on (round 1): one that can't make it, or waits 10 s in vain, changes nothing.
    HANDLE lock = CreateMutexW(nullptr, FALSE, L"Local\\Bosun.Config");
    DWORD owned = lock ? WaitForSingleObject(lock, 10000) : WAIT_FAILED;
    if (owned != WAIT_OBJECT_0 && owned != WAIT_ABANDONED) {
        if (lock) CloseHandle(lock);
        config_reply(json, false, key, "another config save is still running, so nothing was changed; try again");
        return 75;
    }
    LoadedConfig c = load_config();
    int code = 0;
    std::string error;
    if (c.exists && !c.readable) {
        error = narrow(config_path().wstring()) + " can't be read, so it isn't overwritten";
        code = 74;
    } else if (c.exists && !c.file.valid) {
        error = narrow(config_path().wstring()) + " is damaged (" + c.file.error + "), so it isn't overwritten; fix or remove it";
        code = 74;
    } else {
        if (value) c.file.values[key] = *value;
        else c.file.values.erase(key);
        code = write_config(c.file, error);
    }
    if (lock) {
        ReleaseMutex(lock);
        CloseHandle(lock);
    }
    if (code) {
        config_reply(json, false, key, error);
        return code;
    }
    config_reply(json, true, key, value ? key + " saved as " + std::to_string(*value) : key + " removed; it now comes from the variable or the default", value);
    return 0;
}

int bosun_main(const std::vector<std::wstring>& args) {
    if (args.empty()) {
        std::cerr << "usage: bosun run|acquire|status|log|report|instances|config [options] [-- command]\n";
        return 64;
    }
    std::vector<std::wstring> rest(args.begin() + 1, args.end());
    if (args[0] == L"config") return cmd_config(rest);
    Options o;
    try {
        if (!parse_options(rest, o)) {
            std::cerr << "[bosun] " << (o.bad.empty() ? std::string("bad options") : o.bad) << "\n";
            return 64;
        }
    } catch (const std::exception&) {
        std::cerr << "[bosun] bad option value\n";
        return 64;
    }
    apply_limits(o);
    if (o.slots < 1) {
        std::cerr << "[bosun] --slots must be at least 1\n";
        return 64;
    }
    if (args[0] == L"run") return cmd_run(o);
    if (args[0] == L"acquire") return cmd_acquire(o);
    if (args[0] == L"status") return cmd_status(o);
    if (args[0] == L"log") return cmd_log(o);
    if (args[0] == L"report") return cmd_report(o);
    if (args[0] == L"instances") return cmd_instances(o);
    std::cerr << "[bosun] unknown command\n";
    return 64;
}
