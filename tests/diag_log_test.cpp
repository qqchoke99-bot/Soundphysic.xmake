// Tests the diagnostic file sink: session header, buffering, timed flush, rotation
// and the guarantee that a broken directory never takes the mod down.

#include "sprz/DiagLog.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace {

bool fileExists(const std::string& path) {
    struct stat st{};
    return ::stat(path.c_str(), &st) == 0;
}

std::string readAll(const std::string& path) {
    std::string out;
    FILE* f = std::fopen(path.c_str(), "r");
    if (f == nullptr) return out;
    char buffer[4096];
    size_t n = 0;
    while ((n = std::fread(buffer, 1, sizeof(buffer), f)) > 0) out.append(buffer, n);
    std::fclose(f);
    return out;
}

bool contains(const std::string& haystack, const char* needle) {
    return haystack.find(needle) != std::string::npos;
}

bool check(bool condition, const char* what) {
    if (!condition) std::fprintf(stderr, "diag_log_test FAILED: %s\n", what);
    return condition;
}

} // namespace

int main() {
    bool ok = true;

    // A private scratch directory, so the test cannot touch a real mod folder.
    char templ[] = "/tmp/sprz-diag-XXXXXX";
    const char* dir = ::mkdtemp(templ);
    if (dir == nullptr) return 1;
    const std::string root(dir);
    const std::string logPath = root + "/sprz-log.txt";
    const std::string prevPath = root + "/sprz-log.prev.txt";

    // 1. Nothing is written before a directory is known.
    sprz::diag::logPrint("I", "before directory");
    ok &= check(!sprz::diag::fileEnabled(), "file sink stays off with no directory");

    // 2. Opening a session creates the file with a header.
    sprz::diag::setDirectory(root);
    sprz::diag::openSession("9.9.9-test", "1.26.52");
    ok &= check(sprz::diag::fileEnabled(), "file sink enabled after openSession");
    ok &= check(fileExists(logPath), "log file created");
    {
        const std::string content = readAll(logPath);
        ok &= check(contains(content, "automatic diagnostic log"), "header written");
        ok &= check(contains(content, "9.9.9-test"), "version in header");
        ok &= check(contains(content, "1.26.52"), "target Minecraft version in header");
    }

    // 3. Lines are buffered, then reach the disk on a flush. The first flush happens
    //    immediately, so a hard crash cannot lose the opening lines.
    sprz::diag::logPrint("I", "first line after header");
    {
        const std::string content = readAll(logPath);
        ok &= check(contains(content, "first line after header"),
                    "opening line flushed immediately (crash safety)");
    }
    sprz::diag::logPrint("W", "second line");
    sprz::diag::logPrint("E", "third line");
    // flushIfDue() is a no-op until the interval elapses; sleep past it.
    ::usleep(1600 * 1000);
    sprz::diag::flushIfDue();
    {
        const std::string content = readAll(logPath);
        ok &= check(contains(content, "second line"), "buffered W line flushed");
        ok &= check(contains(content, "third line"), "buffered E line flushed");
        ok &= check(contains(content, " W second line"), "level letter recorded");
    }

    // 4. A new session rotates the previous run instead of appending forever.
    sprz::diag::shutdown();
    sprz::diag::openSession("9.9.9-test", "1.26.52");
    ok &= check(fileExists(prevPath), "previous run rotated to .prev.txt");
    ok &= check(contains(readAll(prevPath), "third line"), "rotated file holds the old run");
    ok &= check(!contains(readAll(logPath), "third line"), "new session starts clean");

    // 5. Shutdown closes and flushes.
    sprz::diag::logPrint("I", "final line");
    sprz::diag::shutdown();
    ok &= check(!sprz::diag::fileEnabled(), "shutdown disables the sink");
    ok &= check(contains(readAll(logPath), "final line"), "final line flushed by shutdown");

    // 6. A directory that cannot be written must not break anything.
    sprz::diag::setDirectory("/proc/definitely/not/writable");
    sprz::diag::openSession("9.9.9-test", "1.26.52");
    ok &= check(!sprz::diag::fileEnabled(), "unwritable directory leaves the sink off");
    sprz::diag::logPrint("I", "this must not crash");
    sprz::diag::flushIfDue();
    sprz::diag::shutdown();
    ok &= check(true, "logging against a broken directory is safe");

    // 7. Logging after shutdown stays safe.
    sprz::diag::logPrint("W", "after shutdown");
    sprz::diag::flushIfDue();

    std::remove(logPath.c_str());
    std::remove(prevPath.c_str());
    ::rmdir(dir);

    if (ok) std::puts("diag_log_test: ok");
    return ok ? 0 : 1;
}
