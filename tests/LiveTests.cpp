// Unit tests of the live module, built into the engine's mealkit_tests (engine repo builds only; docs/ENGINE_MODULES.md "Tests").
//   mealkit_tests --only live
#include <limits>
#include <atomic>

#include "mealkit/core/SystemRegistry.h"
#include "mealkit/core/Composition.h"
#include "mealkit/core/DetMath.h"
#include "mealkit/core/Hash.h"
#include "mealkit/core/Log.h"
#include "mealkit/core/Memory.h"
#include "mealkit/core/Random.h"
#if MEALKIT_TEST_FRONT // front end (bug reports, audio): not in the Linux/macOS headless build
#include "mealkit/platform/ProcessPool.h"
#include <chrono>
#include <thread>
#endif
#include "mealkit/core/Zip.h"
#include "mealkit/jobs/Jobs.h"
#include "mealkit/core/Clock.h"
#include "mealkit/platform/Socket.h"
#include "mealkit/core/Reflect.h"
#include "mealkit/core/TextFormat.h"
#include "mealkit/platform/Input.h"
#include "mealkit/platform/Pack.h"
#include "mealkit/platform/Paths.h"
#if MEALKIT_TEST_UI
#include "mealkit/live/Server.h"
#endif

#include "TestRegistry.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>

using namespace mealkit;

namespace {

#if MEALKIT_TEST_UI

// Live connection (mealkit/live/Server.h): connection info file, token paths, Origin, service paths (socket round trips are live_probe in check.ps1)
TEST_CASE(live, live_server) {
    const std::string project = executableDirectory() + "/live_test";
    live::Server server;
    live::ServerConfig c;
    c.kind = "game";
    c.projectDir = project;
    c.projectName = "Test";
    c.token = "tok";
    TEST_CHECK(server.start(c) && server.port() != 0 && server.baseUrl() == server.origin() + "/tok/");
    std::string info;
    TEST_CHECK(readTextFile(server.infoPath(), info) && info.find("\"token\":\"tok\"") != std::string::npos &&
               info.find("\"port\":" + std::to_string(server.port())) != std::string::npos && info.find("\"protocol\":1") != std::string::npos);

    live::Response r = server.handle("GET", "/tok/api/hello", "", "");
    TEST_CHECK(r.status == 200 && r.body.find("\"kind\":\"game\"") != std::string::npos && r.body.find("\"project\":\"Test\"") != std::string::npos);
    TEST_CHECK(server.handle("GET", "/other/api/hello", "", "").status == 404);
    TEST_CHECK(server.handle("GET", "/tok/api/hello", "https://example.com", "").status == 403); // web pages can't call it
    TEST_CHECK(server.handle("GET", "/tok/api/hello", server.origin(), "").status == 200);

    live::Service echo;
    echo.name = "echo";
    echo.allowOrigin = [](const std::string& origin) { return origin == "https://design.penpot.app"; };
    echo.handle = [](const live::Request& req) {
        live::Response out;
        out.body = req.method + " " + req.path + " " + req.query + " " + req.body;
        return out;
    };
    server.addService(echo);
    std::string allow;
    r = server.handle("POST", "/tok/echo/a/b?x=1", "https://design.penpot.app", "hi", &allow);
    TEST_CHECK(r.status == 200 && r.body == "POST a/b x=1 hi" && allow == "https://design.penpot.app");
    TEST_CHECK(server.handle("GET", "/tok/echo/a", "https://example.com", "").status == 403);
    TEST_CHECK(server.handle("GET", "/tok/api/hello", "", "").body.find("\"services\":[\"echo\"]") != std::string::npos);
    TEST_CHECK(!server.listening("stats"));
    server.publish("stats", "{}"); // fine without listeners. Goes into hello's topic list
    TEST_CHECK(server.handle("GET", "/tok/api/hello", "", "").body.find("\"topics\":[\"stats\"]") != std::string::npos);

    // A tool's unsaved texts (POST assets/preview): the server knows whose they are, an owner shows them
    std::map<std::string, std::string> shown;
    bool used = true;
    server.addPreview({".ui", [&](const std::string& file, const std::string* text, std::string& error) {
        if (!used) return error = "not playing", 503;
        if (text && *text == "bad") return error = "line 1: bad", 400;
        if (text) shown[file] = *text;
        else shown.erase(file);
        return 200;
    }});
    const auto preview = [&](const std::string& query, const std::string& text) { return server.handle("POST", "/tok/assets/preview?" + query, "", text); };
    TEST_CHECK(preview("path=ui%2Fa.ui&session=one", "text").status == 200 && shown["ui/a.ui"] == "text");
    TEST_CHECK(preview("path=ui%2Fa.ui&session=one", "bad").status == 400 && shown["ui/a.ui"] == "text");
    TEST_CHECK(preview("path=ui%2Fa.ui&session=one&keep=1", "").status == 200);
    r = preview("path=ui%2Fa.ui&session=two&keep=1", "");
    TEST_CHECK(r.status == 409 && r.body.find("\"taken\":true") != std::string::npos);
    TEST_CHECK(preview("path=ui%2Fa.ui&session=two", "").status == 200 && shown.size() == 1); // only its own can be taken back
    TEST_CHECK(server.handle("GET", "/tok/assets/previews", "", "").body == "{\"extensions\":[\".ui\"],\"previews\":[{\"path\":\"ui/a.ui\",\"session\":\"one\",\"seconds\":5.0}]}");
    TEST_CHECK(preview("path=ui%2Fa.ui&session=one", "").status == 200 && shown.empty());
    r = preview("path=ui%2Fa.ui&session=one&keep=1", "");
    TEST_CHECK(r.status == 409 && r.body.find("taken") == std::string::npos);
    TEST_CHECK(preview("path=a.wav&session=one", "x").status == 415 && preview("path=..%2Fa.ui&session=one", "x").status == 400 && preview("path=a.ui", "x").status == 400);
    used = false;
    TEST_CHECK(preview("path=ui%2Fa.ui&session=one", "text").status == 503);
    TEST_CHECK(live::formValue("a=1&ab=%zz+%41%4&b", "ab") == "%zz A%4" && live::formValue("a=1&b", "b").empty());

    const std::string path = server.infoPath();
    server.stop();
    TEST_CHECK(!fileExists(path));
    // Files left by abnormal exits (missing pid) are deleted by the next server
    TEST_CHECK(writeTextFile(project + "/build/live/game-4000000000.json", "{}"));
    TEST_CHECK(server.start(c));
    TEST_CHECK(!fileExists(project + "/build/live/game-4000000000.json"));
    server.stop();
}
#endif

} // namespace
