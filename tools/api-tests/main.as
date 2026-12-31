// API tests: one or more tests for every function and property of the script API, run in the game by
// tools/api_tests.py, which installs this plugin for the run only.
//
// The plugin drives the game itself (Console::Run gives it the host's test commands) through phases, each a place in
// the game some APIs need: the main menu, the Customize page, a track before and during a race, a replay, the track
// editor and a test run in it. In each it runs that phase's tests one after another. A test is a function called
// every frame until it answers: PASS, a reason it failed, or "SKIP: why". Each answer is logged as
//   RESULT PASS|FAIL|SKIP <test> covers=<API keys> | <detail>
// and "DONE" at the end. The runner maps the keys to the documented API, so a function no test covers shows up too.
//
// Tests only use what a plugin sees. Where a function has an effect a plugin can't read back, the test reads the host's
// log (Log::Line) or asks the host's test commands for the game's state.

[Setting name="Phases" description="The phases to run, by name, comma separated ('all' for every one)"]
string Phases = "all";

[Setting name="Track" description="The track for the track and race phases: 'workshop:<id>', 'local:<file>', or an official level ('' for the first)"]
string Track = "";

[Setting name="Workshop" description="The published file id of the workshop track for the workshop phase ('' for the first search result)"]
string Workshop = "";

[Setting name="Editor map" description="Part of the name of a saved map to open in the editor (opened, never saved)"]
string EditorMap = "";

[Setting name="Test switch" description="Used by the Settings tests"]
bool TestSwitch = false;

[Setting name="Test number" min=0 max=10 description="Used by the Settings tests"]
int TestNumber = 3;

[Setting name="Test text" description="Used by the Settings tests"]
string TestText = "hello";

[Setting name="Test choice" choices="Red|Green|Blue" description="Used by the Settings tests"]
string TestChoice = "Green";

const string PASS = "ok";
const string WAIT = "";
const string ME = "api-tests";

funcdef string TestFn();
funcdef bool PhaseFn();

class Test
{
    string phase, name, covers;
    TestFn@ fn;
    double timeout;
}

class Phase
{
    string name;
    PhaseFn@ enter;             // called every frame until it answers true: the game is where the phase's tests run
    double timeout;
}

array<Test@> tests;
array<Phase@> phases;
int phaseIndex = -1, testIndex = -1;
bool entering = false, done = false;
double phaseStarted = 0, startedAt = -1;
int passed = 0, failed = 0, skipped = 0;
int settingsChanged = 0;

// Per test: cleared before each one starts.
int uCard = -1;
UI::Window@ uCardWin;
int step = 0;
double t0 = 0;
uint mark = 0;                  // the log's line count when the test started
int id1 = 0, id2 = 0, id3 = 0;
double d1 = 0, d2 = 0, d3 = 0, d4 = 0, d5 = 0, d6 = 0;
string s1 = "";
// Kept between tests.
UI::Window@ win;
UI::Window@ clearWin;
UI::Window@ hoverWin;
UI::Window@ tabWin;
UI::TextInput@ clearInput;
string level = "";              // the first official track
string savedBall = "";

void Add(const string &in phase, const string &in name, const string &in covers, TestFn@ fn, double timeout = 20)
{
    Test t;
    t.phase = phase;
    t.name = name;
    t.covers = covers;
    @t.fn = fn;
    t.timeout = timeout;
    tests.insertLast(t);
}

void AddPhase(const string &in name, PhaseFn@ enter, double timeout = 90)
{
    Phase p;
    p.name = name;
    @p.enter = enter;
    p.timeout = timeout;
    phases.insertLast(p);
}

// --- helpers ------------------------------------------------------------------------------------------------------------
// The track phase's track: opened, and whether it's the one on screen.
// The phases' track: the Track setting (the test map, from tools/api_tests.py), else Leth Trial 01 (it has checkpoints
// besides the finish, so its runs have splits), else the first track. "" while the game has no track list yet.
string ChooseLevel()
{
    if (Track != "")
        return Track;
    array<string>@ levels = Tracks::Official();
    if (levels.length() == 0)
        return "";
    return levels.find("Map_LethTrial_01") >= 0 ? "Map_LethTrial_01" : levels[0];
}

// (the race phase run without the track phase chooses it here: an empty level name crashed the game)
void OpenLevel()
{
    if (level == "")
        level = ChooseLevel();
    if (level == "")
        return;
    if (level.findFirst("workshop:") == 0)
        Tracks::OpenWorkshop(level.substr(9));          // a workshop track (a test map of the project's own)
    else if (level.findFirst("local:") == 0)
        Tracks::OpenLocal(level.substr(6));             // an unpublished map in the sandbox's maps folder
    else
        Tracks::Open(level);
}

bool OnLevel()
{
    if (!Race::OnTrack() || level == "")
        return false;
    string key = Race::TrackKey();
    if (level.findFirst("workshop:") == 0)
        return key.findFirst("custom:" + level.substr(9) + ":") == 0;
    if (level.findFirst("local:") == 0)
        return key.findFirst("custom:local:") == 0;
    return key == "map:" + level;
}

double Elapsed() { return Host::Time() - t0; }

bool LogSince(const string &in fragment)
{
    for (uint i = mark; i < Log::LineCount(); i++)
        if (Log::Line(i).findFirst(fragment) >= 0)
            return true;
    return false;
}

string LogLineSince(const string &in fragment)
{
    for (uint i = mark; i < Log::LineCount(); i++)
        if (Log::Line(i).findFirst(fragment) >= 0)
            return Log::Line(i);
    return "";
}

double Abs(double v) { return v < 0 ? -v : v; }

string Repeat(const string &in text, int times)
{
    string repeated = "";
    for (int i = 0; i < times; i++)
        repeated += text;
    return repeated;
}

string Near(double got, double want, const string &in what, double tolerance = 1e-6)
{
    return Abs(got - want) <= tolerance ? PASS : what + ": got " + got + ", want " + want;
}

string Is(bool ok, const string &in why)
{
    return ok ? PASS : why;
}

// Every failure of a list of checks (all of them were run), or PASS. Each names the API it is about, so the runner
// fails only those and counts the test's other APIs as checked.
// A mesh curve placed at (x, y, z), turned by pitch and yaw: Editor::CurvePoints has its data's points (CurveData, along
// the piece's own x) in the world: its first point at the piece, the others along the piece's forward, the rotation and
// the tangents turned with it.
// A tube's Entrance and Exit are in the world: within `within` units of where the tube was placed (one piece is far
// smaller than the 11000 units the test pieces are lifted, so points left in the piece's own space would fail).
string EndsNear(const string &in sockets, double x, double y, double z, double within)
{
    int ends = 0;
    for (int i = 0; i < Json::Count(sockets, ""); i++)
    {
        string name = Json::String(sockets, "" + i + ".name", "");
        if (name != "Entrance" && name != "Exit")
            continue;
        double dx = Json::Number(sockets, "" + i + ".location.0", 0) - x, dy = Json::Number(sockets, "" + i + ".location.1", 0) - y,
               dz = Json::Number(sockets, "" + i + ".location.2", 0) - z;
        double d = Math::sqrt(dx * dx + dy * dy + dz * dz);
        if (d > within)
            return "Editor::Sockets: the tube's " + name + " is " + d + " units from the tube, want at most " + within;
        ends++;
    }
    return ends >= 2 ? PASS : "Editor::Sockets: " + ends + " tube ends read";
}
string CurveInWorld(const string &in data, const string &in points, double x, double y, double z, double pitch, double yaw)
{
    int n = Json::Count(points, "points");
    if (n < 2 || n != Json::Count(data, "points"))
        return "Editor::CurvePoints has " + n + " points, Editor::CurveData " + Json::Count(data, "points");
    double p = pitch * 3.141592653589793 / 180, w = yaw * 3.141592653589793 / 180;
    double fx = Math::cos(p) * Math::cos(w), fy = Math::cos(p) * Math::sin(w), fz = Math::sin(p);   // the piece's forward
    array<string> c;
    for (int i = 0; i < n; i++)
    {
        string at = "points." + i + ".";
        double along = Json::Number(data, at + "p.0", 0);
        if (Abs(Json::Number(data, at + "p.1", 0)) > 0.01 || Abs(Json::Number(data, at + "p.2", 0)) > 0.01)
            return "Editor::CurveData: a new mesh curve's point " + i + " isn't on its x axis: " + data;
        c.insertLast(Near(Json::Number(points, at + "location.0", 0), x + along * fx, "Editor::CurvePoints point " + i + " x (world)", 0.5));
        c.insertLast(Near(Json::Number(points, at + "location.1", 0), y + along * fy, "Editor::CurvePoints point " + i + " y (world)", 0.5));
        c.insertLast(Near(Json::Number(points, at + "location.2", 0), z + along * fz, "Editor::CurvePoints point " + i + " z (world)", 0.5));
        c.insertLast(Near(Json::Number(points, at + "rotation.0", 0), pitch, "Editor::CurvePoints point " + i + " pitch (world)", 0.05));
        c.insertLast(Near(Json::Number(points, at + "rotation.1", 0), yaw, "Editor::CurvePoints point " + i + " yaw (world)", 0.05));
        for (uint k = 0; k < 2; k++)
        {
            string t = at + (k == 0 ? "arrive." : "leave.");
            double tx = Json::Number(points, t + "0", 0), ty = Json::Number(points, t + "1", 0), tz = Json::Number(points, t + "2", 0);
            double len = Math::sqrt(tx * tx + ty * ty + tz * tz);
            c.insertLast(Is(len > 1 && Abs(tx / len - fx) < 0.001 && Abs(ty / len - fy) < 0.001 && Abs(tz / len - fz) < 0.001,
                            "Editor::CurvePoints point " + i + " " + (k == 0 ? "arrive" : "leave") + " tangent not along the piece's forward in the world: " + tx + "," + ty + "," + tz));
        }
    }
    return All(c);
}

string All(const array<string> &in checks)
{
    string failures = "";
    for (uint i = 0; i < checks.length(); i++)
        if (checks[i] != PASS)
            failures += (failures == "" ? "" : "; ") + checks[i];
    return failures == "" ? PASS : "checks: " + failures;
}

int MyPlugin()
{
    for (uint i = 0; i < Plugins::Count(); i++)
        if (Plugins::Id(i) == ME)
            return int(i);
    return -1;
}

int MySetting(const string &in name)
{
    for (uint i = 0; i < Settings::Count(); i++)
        if (Settings::Plugin(i) == ME && Settings::Name(i) == name)
            return int(i);
    return -1;
}

bool InMenu() { return !Race::OnTrack() && !Editor::IsOpen() && !Replay::IsActive(); }

// The host's UI status line (test command "state"), once it has been logged: what is really on screen.
string ScreenState()
{
    string line = LogLineSince("test: state");
    return line;
}

// --- the runner -------------------------------------------------------------------------------------------------------
bool Wanted(const string &in phase)
{
    if (Phases == "all" || Phases == "")
        return true;
    array<string>@ list = Phases.split(",");
    for (uint i = 0; i < list.length(); i++)
        if (list[i] == phase)
            return true;
    return false;
}

void Report(Test@ t, const string &in result)
{
    string kind = result == PASS ? "PASS" : result.findFirst("SKIP:") == 0 ? "SKIP" : "FAIL";
    if (kind == "PASS") passed++;
    else if (kind == "SKIP") skipped++;
    else failed++;
    string detail = result == PASS ? "" : result;
    Log::Info("RESULT " + kind + " " + t.name + " covers=" + t.covers + " | " + detail);
}

void NextPhase()
{
    while (true)
    {
        phaseIndex++;
        if (phaseIndex >= int(phases.length()))
        {
            done = true;
            Log::Info("DONE passed=" + passed + " failed=" + failed + " skipped=" + skipped);
            return;
        }
        if (Wanted(phases[phaseIndex].name))
            break;
        for (uint i = 0; i < tests.length(); i++)
            if (tests[i].phase == phases[phaseIndex].name)
                Report(tests[i], "SKIP: phase " + phases[phaseIndex].name + " not run");
    }
    Log::Info("PHASE " + phases[phaseIndex].name);
    entering = true;
    phaseStarted = Host::Time();
    ResetScratch();
}

void ResetScratch()
{
    step = 0;
    t0 = Host::Time();
    mark = Log::LineCount();
    id1 = id2 = id3 = 0;
    d1 = d2 = d3 = d4 = d5 = d6 = 0;
    s1 = "";
}

// The next test of this phase after testIndex, or -1.
int NextTestOf(const string &in phase)
{
    for (int i = testIndex + 1; i < int(tests.length()); i++)
        if (tests[i].phase == phase)
            return i;
    return -1;
}

void Main()
{
    Register();
    startedAt = Host::Time();
    Log::Info("api tests ready: " + tests.length() + " tests in " + phases.length() + " phases");
}

void OnSettingsChanged()
{
    settingsChanged++;
}

void Update(float dt)
{
    if (done)
        return;
    if (phaseIndex < 0)
    {
        if (Host::Time() - startedAt < 8)            // the menu settles (the game's loading screen covers it)
            return;
        NextPhase();
        return;
    }
    Phase@ p = phases[phaseIndex];
    if (entering)
    {
        if (p.enter())
        {
            entering = false;
            testIndex = -1;
            testIndex = NextTestOf(p.name);
            ResetScratch();
            if (testIndex < 0)
                NextPhase();
            return;
        }
        if (Host::Time() - phaseStarted > p.timeout)
        {
            Log::Warn("could not get to phase " + p.name);
            testIndex = -1;
            for (int i = NextTestOf(p.name); i >= 0; )
            {
                Report(tests[i], "couldn't get to phase " + p.name);
                testIndex = i;
                i = NextTestOf(p.name);
            }
            testIndex = -1;
            NextPhase();
        }
        return;
    }
    Test@ t = tests[testIndex];
    string result = t.fn();
    if (result == WAIT && Host::Time() - t0 > t.timeout)
        result = "timed out after " + int(t.timeout) + " s (step " + step + ")";
    if (result == WAIT)
        return;
    Report(t, result);
    testIndex = NextTestOf(p.name);
    ResetScratch();
    if (testIndex < 0)
        NextPhase();
}

// --- phases ---------------------------------------------------------------------------------------------------------------
int pstep = 0;
double pt = 0;
string localStartMap = "";
string syncStartMap = "";

void Register()
{
    // The main menu: everything that needs no track.
    AddPhase("core", function() { return InMenu(); });
    AddPhase("ui", function() { return InMenu(); });
    AddPhase("customize", function() {
        if (pstep == 0)
        {
            Console::Run("call WBP_MainMenu_UIManager_C DoCustomize Transient");
            pt = Host::Time();
            pstep = 1;
        }
        return Host::Time() - pt > 4;
    });
    AddPhase("tracks", function() { pstep = 0; return true; });
    AddPhase("replay", function() {
        if (pstep == 0)
        {
            Console::Run("fakereplay on 30");
            pstep = 1;
        }
        return Replay::IsActive();
    });
    // A track, before the race starts: opened with Tracks::Open (tested by getting here).
    AddPhase("track", function() {
        if (pstep != 10)
        {
            Console::Run("fakereplay off");
            level = ChooseLevel();
            if (level == "")
                return false;
            OpenLevel();
            pstep = 10;
            pt = Host::Time();
        }
        return Race::OnTrack() && Race::TrackKey() != "" && Host::Time() - pt > 8;
    });
    // A fresh run used by the continuous-respawn test. Kept separate from the general race phase so its restart,
    // R and kill-zone events are measured before another test can change the attempt or checkpoint.
    AddPhase("continuousrespawn", function() {
        if (Race::IsActive())
            return OnLevel();
        if (Host::Time() - pt > 3)
        {
            pt = Host::Time();
            if (OnLevel())
                Console::Run("callx WBP_RaceUIManager_C ButtonActionRouter_Play Transient | u8:0");
            else if (Tracks::OpenState() != "opening")
                OpenLevel();
        }
        return false;
    }, 60);
    // A plugin-owned unpublished map, left on its pre-race screen. The test itself starts it through Race::StartLocal.
    // It is made here instead of relying on --track local:..., so ordinary full-suite runs exercise the API too.
    AddPhase("localstart", function() {
        if (pstep != 12)
        {
            localStartMap = Tracks::CreateTemporaryMap("api test local start", Plugins::ReadFile("localstart_test.balledit"));
            if (localStartMap == "")
                return false;
            level = "local:" + localStartMap;
            OpenLevel();
            pstep = 12;
            pt = Host::Time();
        }
        return OnLevel() && Race::TrackKey().findFirst("custom:local:") == 0 && Host::Time() - pt > 8;
    }, 60);
    // A plugin-owned unpublished map on its pre-race screen, for synchronized starts and the forced free camera.
    AddPhase("syncstart", function() {
        if (pstep != 14)
        {
            syncStartMap = Tracks::CreateTemporaryMap("api test sync start", Plugins::ReadFile("localstart_test.balledit"));
            if (syncStartMap == "")
                return false;
            level = "local:" + syncStartMap;
            OpenLevel();
            pstep = 14;
            pt = Host::Time();
        }
        return OnLevel() && Race::TrackKey().findFirst("custom:local:") == 0 && Host::Time() - pt > 8;
    }, 60);
    // The race: started with the track's own play button, and only on the phase's track. (2026-10-08: an Enter posted
    // here took the test map back to the main menu, and the next ones started the menu's first official track, which
    // the sandbox then forced into practice.) Anywhere else the track is opened again instead.
    AddPhase("race", function() {
        if (Race::IsActive())
            return OnLevel();
        if (Host::Time() - pt > 3)
        {
            pt = Host::Time();
            if (OnLevel())
                Console::Run("callx WBP_RaceUIManager_C ButtonActionRouter_Play Transient | u8:0");
            else if (Tracks::OpenState() != "opening")
                OpenLevel();
        }
        return false;
    }, 60);
    // A workshop track, found by search and opened with OpenWorkshop.
    AddPhase("workshop", function() {
        if (pstep != 20)
        {
            pstep = 20;
            if (Workshop != "")
                s1 = Workshop;                                  // a given track, not whatever the search finds
            else
                Tracks::Search("sky");
            if (Workshop != "")
                Tracks::OpenWorkshop(s1);
            pt = Host::Time();
        }
        if (pstep == 20 && Tracks::SearchState() == "done" && Tracks::ResultCount() > 0 && s1 == "")
        {
            s1 = Tracks::ResultId(0);
            Tracks::OpenWorkshop(s1);
        }
        return Race::OnTrack() && Race::IsCustomTrack() && Race::TrackKey() != "";
    }, 120);
    // The track editor, with a saved map (opened from the Create page, never saved).
    AddPhase("editor", function() {
        if (pstep != 30)
        {
            pstep = 30;
            pt = Host::Time();
            Console::Run("open Map_MainMenu");
        }
        if (Host::Time() - pt > 12 && Host::Time() - pt < 13)
            Console::Run("openmap " + EditorMap);
        return Editor::IsOpen() && Editor::Pieces().length() > 1 && Host::Time() - pt > 20;
    }, 120);
    // A test run in the editor.
    AddPhase("editortest", function() {
        if (pstep != 40)
        {
            pstep = 40;
            Console::Run("callx W_MapEditor_C BndEvt__W_MapEditor_WBP_PlayFromStartButton_K2Node_ComponentBoundEvent_2_ButtonPressed__DelegateSignature BallgameGameInstance | i:0");
        }
        return Editor::IsTesting();
    }, 40);

    RegisterCore();
    RegisterUi();
    RegisterCustomize();
    RegisterTracks();
    RegisterReplay();
    RegisterTrack();
    RegisterRace();
    RegisterWorkshop();
    RegisterEditor();
    RegisterLocalMapsNetSources();
    Add("core", "Together plugin message guards", "Together::SendPluginMessage,Together::NextPluginMessage", function() {
        if (Together::LobbyState() != "none")
        {
            Together::LeaveLobby();
            return WAIT;
        }
        string sender = "stale", message = "stale";
        if (Together::SendPluginMessage("test") || Together::NextPluginMessage(sender, message) || sender != "" || message != "")
            return "plugin messages escaped their lobby guard";
        return PASS;
    });
}

// --- core: Math, Log, Host, Plugins, Settings, Registry, Console, Storage, Input -----------------------------------------
void RegisterCore()
{
    Add("core", "Math sin cos tan", "Math::sin,Math::cos,Math::tan", function() {
        array<string> c = {Near(Math::sin(Math::atan(1) * 2), 1, "Math::sin(pi/2)"), Near(Math::cos(0), 1, "Math::cos(0)"), Near(Math::tan(Math::atan(1)), 1, "Math::tan(pi/4)")};
        return All(c);
    });
    Add("core", "Math asin acos atan atan2", "Math::asin,Math::acos,Math::atan,Math::atan2", function() {
        double pi = 3.141592653589793;
        array<string> c = {Near(Math::asin(1), pi / 2, "Math::asin(1)"), Near(Math::acos(1), 0, "Math::acos(1)"), Near(Math::atan(1), pi / 4, "Math::atan(1)"),
                           Near(Math::atan2(1, -1), 3 * pi / 4, "Math::atan2(1,-1)")};
        return All(c);
    });
    Add("core", "Math sqrt pow abs floor ceil", "Math::sqrt,Math::pow,Math::abs,Math::floor,Math::ceil", function() {
        array<string> c = {Near(Math::sqrt(9), 3, "Math::sqrt(9)"), Near(Math::pow(2, 10), 1024, "Math::pow(2,10)"), Near(Math::abs(-2.5), 2.5, "Math::abs(-2.5)"),
                           Near(Math::floor(-2.5), -3, "Math::floor(-2.5)"), Near(Math::ceil(2.1), 3, "Math::ceil(2.1)")};
        return All(c);
    });
    Add("core", "Data pack and digest", "Data::Pack,Data::Unpack,Data::Digest", function() {
        string value = "";
        for (int i = 0; i < 200; i++)
            value += "round map snapshot | player placements | replay data\n";
        string packed = Data::Pack(value);
        string damaged = packed;
        if (damaged.length() > 12)
            damaged[damaged.length() / 2] = damaged[damaged.length() / 2] == 65 ? 66 : 65;
        string oversized = "x";
        for (int i = 0; i < 22; i++)
            oversized += oversized;
        // The first base64 letter holds the top 6 bits of the format byte (1, so "A"); "B" makes it 5, an unknown
        // format, with everything after it unchanged.
        string otherFormat = "B" + packed.substr(1);
        array<string> c = {Is(packed != "" && packed.findFirst("=") < 0, "Data::Pack returned invalid text"),
                           Is(packed.substr(0, 1) == "A" && Data::Unpack(otherFormat) == "", "Data::Unpack accepted an unknown format byte"),
                           Is(Data::Unpack(packed) == value, "Data::Unpack did not restore the text"),
                           Is(Data::Unpack(packed + "AAAA") == "", "Data::Unpack accepted trailing data"),
                           Is(Data::Unpack(packed + "\0\0\0\0") == "", "Data::Unpack accepted trailing NULs"),
                           Is(Data::Unpack(damaged) != value, "Data::Unpack accepted damaged data as the original"),
                           Is(Data::Unpack("not base64!") == "", "Data::Unpack accepted malformed text"),
                           Is(Data::Pack("") == "", "Data::Pack accepted an empty input"),
                           Is(Data::Pack(oversized) == "", "Data::Pack accepted more than 2 MB"),
                           Is(Data::Digest("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", "Data::Digest wrong SHA-256"),
                           Is(Data::Digest(oversized) == "", "Data::Digest accepted more than 2 MB")};
        return All(c);
    });

    // Create Together outside a session: what this game is, the address and map checks (a player's game joins only Steam
    // addresses, a test copy only loopback ones; only saved maps open), arming the next editor as a listen server, and a
    // lobby round trip (made, its data, found by its code, left). NewMap isn't called: it would leave the menu for the
    // editor (the create together sessions are tested end to end in two slots).
    Add("core", "Together outside a session", "Together::Backend,Together::NetMode,Together::IsHosting,Together::IsJoined,Together::Players,Together::OwnAddress,Together::Join,Together::Leave,Together::SavedMaps,Together::OpenMap,Together::NewMap,Together::HostNextEditor,Together::HostNextArmed,Together::InviteDialog,Together::TakeInvite,Together::OwnName,Together::CreateLobby,Together::LobbyState,Together::LobbyId,Together::IsLobbyOwner,Together::SetLobbyData,Together::LobbyData,Together::SetLobbyType,Together::SetLobbyJoinable,Together::LobbyMaxPlayers,Together::LobbyMembers,Together::FindLobbies,Together::Searching,Together::FoundCount,Together::FoundId,Together::FoundData,Together::FoundPlayers,Together::FoundMaxPlayers,Together::FoundIsFriend,Together::JoinLobby,Together::LeaveLobby,Together::LobbyMemberIds,Together::LobbyOwnerId,Together::OwnId,Together::SetSessionCode,Together::SetJoinCode,Together::TakeNotice,Together::NewSessionCode,Together::CodeAccepted,Host::SetClipboard", function() {
        if (step == 0)
        {
            string backend = Together::Backend();
            Together::HostNextEditor(true);
            bool armed = Together::HostNextArmed();
            Together::HostNextEditor(false);
            Together::Leave();                  // nothing to leave: stays here
            Together::TakeNotice();             // whatever was there, taken: a second call has nothing (taken once)
            bool noticeTakenOnce = Together::TakeNotice() == "";
            array<string> c = {Is(backend == "test" || backend == "steam" || backend == "none", "Together::Backend " + backend),
                               Is(Together::NetMode() == "standalone", "Together::NetMode " + Together::NetMode()),
                               Is(!Together::IsHosting() && !Together::IsJoined(), "Together::IsHosting / IsJoined outside a session"),
                               Is(Together::Players() >= 1, "Together::Players " + Together::Players()),
                               Is(Together::OwnAddress() != "", "Together::OwnAddress empty"),
                               Is(!Together::Join("8.8.8.8:7777"), "Together::Join took an internet address"),
                               Is(!Together::OpenMap("C:/Windows/win.ini"), "Together::OpenMap opened a file outside the maps folder"),
                               Is(Together::SavedMaps().length() == 0 || Together::SavedMaps()[0].findFirst(".balledit") > 0, "Together::SavedMaps"),
                               Is(armed && !Together::HostNextArmed(), "Together::HostNextEditor / HostNextArmed"),
                               Is(!Together::InviteDialog(), "Together::InviteDialog without a lobby"),
                               Is(Together::TakeInvite() == "", "Together::TakeInvite without an invite"),
                               Is(Together::OwnName() != "", "Together::OwnName empty"),
                               Is(noticeTakenOnce, "Together::TakeNotice: a notice given twice"),
                               Is(!Together::CodeAccepted(), "Together::CodeAccepted outside a lobby"),
                               Is(!Host::SetClipboard("") && !Host::SetClipboard("a\nb"),"Host::SetClipboard refuses empty and multi-line text"),
                               Is(!Host::SetClipboard(Repeat("a", 201)), "Host::SetClipboard took 201 characters"),
                               Is(Together::NewSessionCode().length() == 8 && Together::NewSessionCode() != Together::NewSessionCode(), "Together::NewSessionCode")};
            Together::SetSessionCode("");
            Together::SetJoinCode("");
            if (backend != "test")
                return All(c);                  // a lobby round trip only in a test copy (never a real Steam lobby)
            string first = All(c);
            if (first != PASS)
                return first;
            Together::CreateLobby(Together::Code, 3);
            t0 = Host::Time();
            step = 1;
            return WAIT;
        }
        if (step == 1)
        {
            if (Together::LobbyState() != "in lobby")
            {
                if (Elapsed() < 5)
                    return WAIT;
                Together::LeaveLobby();
                return "Together::CreateLobby: " + Together::LobbyState();
            }
            Together::SetLobbyData("ch", "APITST");
            Together::SetLobbyData("ct", "1");      // what lists and code searches look for (a session's plugin tags it)
            array<string> c = {Is(Together::IsLobbyOwner(), "Together::IsLobbyOwner"), Is(Together::LobbyId() != "", "Together::LobbyId empty"),
                               Is(Together::LobbyData("ch") == "APITST", "Together::SetLobbyData / LobbyData"),
                               Is(Together::LobbyOwnerId() == Together::OwnId() && Together::LobbyMemberIds().length() == 1 &&
                                  Together::LobbyMemberIds()[0] == Together::OwnId(), "Together::LobbyOwnerId / OwnId / LobbyMemberIds"),
                               Is(Together::SetLobbyType(Together::Code) && Together::SetLobbyJoinable(true), "Together::SetLobbyType / SetLobbyJoinable"),
                               Is(Together::LobbyMaxPlayers() == 3, "Together::LobbyMaxPlayers " + Together::LobbyMaxPlayers()),
                               Is(Together::LobbyMembers().length() == 1, "Together::LobbyMembers " + Together::LobbyMembers().length())};
            string r = All(c);
            if (r != PASS)
            {
                Together::LeaveLobby();
                return r;
            }
            Together::FindLobbies("APITST");
            t0 = Host::Time();
            step = 2;
            return WAIT;
        }
        if (step == 2)
        {
            if (Together::Searching())
            {
                if (Elapsed() < 5)
                    return WAIT;
                Together::LeaveLobby();
                return "Together::Searching never ended";
            }
            string id = Together::LobbyId();
            int n = Together::FoundCount();
            array<string> c = {Is(n >= 1 && Together::FoundId(0) == id, "Together::FindLobbies / FoundCount / FoundId: " + n),
                               Is(n >= 1 && Together::FoundData(0, "ch") == "APITST", "Together::FoundData"),
                               Is(n >= 1 && Together::FoundPlayers(0) == 1 && Together::FoundMaxPlayers(0) == 3, "Together::FoundPlayers / FoundMaxPlayers"),
                               Is(n >= 1 && !Together::FoundIsFriend(0), "Together::FoundIsFriend on a code lobby")};
            Together::LeaveLobby();
            bool left = Together::LobbyState() == "none";
            Together::JoinLobby("1");           // no such lobby
            bool refused = Together::LobbyState().findFirst("error") == 0;
            c.insertLast(Is(left, "Together::LeaveLobby"));
            c.insertLast(Is(refused, "Together::JoinLobby of no lobby: " + Together::LobbyState()));
            return All(c);
        }
        return WAIT;
    });
    // A window as the page of a tab on the Create page: shut until it's opened.
    Add("core", "Window as a Create page tab", "UI::Window.DockInCreatePage", function() {
        UI::Window@ w = UI::CreateWindow();
        w.DockInCreatePage("api tests");
        w.AddText("api tests page", 16);
        bool open = w.IsTabOpen();
        w.visible = false;
        return Is(!open, "UI::Window.IsTabOpen true for a Create page tab nobody opened");
    });

    Add("core", "Log writes and reads back", "Log::Info,Log::Warn,Log::Error,Log::LineCount,Log::Line", function() {
        uint before = Log::LineCount();
        Log::Info("api-test info line");
        Log::Warn("api-test warn line");
        Log::Error("api-test error line");
        if (Log::LineCount() != before + 3)
            return "Log::LineCount went from " + before + " to " + Log::LineCount() + ", want +3";
        array<string> c = {Is(Log::Line(before).findFirst("[info] [api-tests] api-test info line") >= 0, "Log::Info line: " + Log::Line(before)),
                           Is(Log::Line(before + 1).findFirst("[warn] [api-tests] api-test warn line") >= 0, "Log::Warn line: " + Log::Line(before + 1)),
                           Is(Log::Line(before + 2).findFirst("[error] [api-tests] api-test error line") >= 0, "Log::Error line: " + Log::Line(before + 2)),
                           Is(Log::Line(999999999) == "", "Log::Line past the end is not empty")};
        return All(c);
    });

    Add("core", "Host version and time", "Host::Version,Host::Time", function() {
        if (step == 0)
        {
            d1 = Host::Time();
            step = 1;
            return WAIT;
        }
        if (Elapsed() < 0.3)
            return WAIT;
        array<string> parts = Host::Version().split(".");
        array<string> c = {Is(parts.length() == 3 && parseInt(parts[0]) >= 0 && parts[1] != "", "Host::Version '" + Host::Version() + "' is not x.y.z"),
                           Is(Host::Time() > d1 + 0.2, "Host::Time did not advance: " + d1 + " then " + Host::Time())};
        return All(c);
    });
    Add("core", "Host window", "Host::WindowMaximized,Host::WindowFitsScreen,Host::MaximizeWindow,Host::MaximizeAtStart", function() {
        // Only asked, never changed: maximizing is tested only on a window that is maximized already (a no-op).
        bool maximized = Host::WindowMaximized();
        bool fits = Host::WindowFitsScreen();
        if (maximized && !Host::MaximizeWindow())
            return "Host::MaximizeWindow on a maximized window answered false";
        Host::MaximizeAtStart(1);
        Host::MaximizeAtStart(0);            // and taken back: window_at_start.txt keeps no entry for this plugin
        Log::Info("window maximized " + maximized + ", fits the screen " + fits);
        return PASS;
    });
    Add("core", "Host::OpenUrl refuses other sites", "Host::OpenUrl", function() {
        Host::OpenUrl("https://example.com/");
        return Is(LogSince("not opening https://example.com/"), "Host::OpenUrl logged no refusal for a non-GitHub URL");
    });
    Add("core", "Host::MapNumber", "Host::MapNumber", function() {
        return Is(Host::MapNumber() >= 0, "Host::MapNumber " + Host::MapNumber());
    });

    Add("core", "Plugins lists this plugin", "Plugins::Count,Plugins::Id,Plugins::Name,Plugins::Version,Plugins::Status,Plugins::Author,Plugins::Description,Plugins::Icon,Plugins::Essential,Plugins::Enabled", function() {
        int i = MyPlugin();
        if (i < 0)
            return "Plugins::Count/Plugins::Id: this plugin is not in the list of " + Plugins::Count();
        uint u = uint(i);
        array<string> c = {Is(Plugins::Name(u) == "API tests", "Plugins::Name '" + Plugins::Name(u) + "'"),
                           Is(Plugins::Version(u) == "0.0.1", "Plugins::Version '" + Plugins::Version(u) + "'"),
                           Is(Plugins::Status(u) == "running", "Plugins::Status '" + Plugins::Status(u) + "'"),
                           Is(Plugins::Author(u) == "AnythingGoes", "Plugins::Author '" + Plugins::Author(u) + "'"),
                           Is(Plugins::Description(u).findFirst("Tests every") == 0, "Plugins::Description '" + Plugins::Description(u) + "'"),
                           Is(Plugins::Icon(u) == "" || Plugins::Icon(u).findFirst("api-tests") >= 0, "Plugins::Icon '" + Plugins::Icon(u) + "'"),
                           Is(!Plugins::Essential(u), "Plugins::Essential: this plugin is essential"),
                           Is(Plugins::Enabled(u), "Plugins::Enabled: this plugin is not enabled"),
                           Is(Plugins::Id(99999) == "", "Plugins::Id past the end is not empty")};
        bool manager = false;
        for (uint k = 0; k < Plugins::Count(); k++)
            manager = manager || (Plugins::Id(k) == "plugin-manager" && Plugins::Essential(k));
        c.insertLast(Is(manager, "Plugins::Essential: the plugin manager is not listed as essential"));
        return All(c);
    });
    Add("core", "Plugins install state", "Plugins::IsInstalled,Plugins::InstalledVersion,Plugins::Pending,Plugins::DefaultIcon,Plugins::Folder,Plugins::HostUpdateState", function() {
        string folder = Plugins::Folder();
        string hostUpdate = Plugins::HostUpdateState();
        array<string> c = {Is(Plugins::IsInstalled(ME), "Plugins::IsInstalled(self) false"), Is(!Plugins::IsInstalled("no-such-plugin"), "Plugins::IsInstalled(missing) true"),
                           Is(Plugins::InstalledVersion(ME) == "0.0.1", "Plugins::InstalledVersion '" + Plugins::InstalledVersion(ME) + "'"),
                           Is(Plugins::InstalledVersion("no-such-plugin") == "", "Plugins::InstalledVersion(missing) not empty"),
                           Is(Plugins::Pending("no-such-plugin") == "", "Plugins::Pending '" + Plugins::Pending("no-such-plugin") + "'"),
                           Is(Plugins::DefaultIcon() != "", "Plugins::DefaultIcon empty"),
                           Is(folder.findFirst("plugins\\api-tests\\") > 0, "Plugins::Folder '" + folder + "'"),
                           Is(hostUpdate == "" || hostUpdate == "downloading" || hostUpdate == "restart" || hostUpdate.findFirst("error") == 0,
                              "Plugins::HostUpdateState '" + hostUpdate + "'")};
        return All(c);
    });
    Add("core", "Plugins management is the plugin manager's", "Plugins::Install,Plugins::Remove,Plugins::SetEnabled,Plugins::UpdateHost,Plugins::ShowManager,Plugins::ManagerShown", function() {
        Plugins::Install("no-such-plugin");
        Plugins::Remove("no-such-plugin");
        Plugins::SetEnabled("no-such-plugin", false);
        Plugins::UpdateHost();
        Plugins::ShowManager(true);
        int refusals = 0;
        for (uint i = mark; i < Log::LineCount(); i++)
            if (Log::Line(i).findFirst("[api-tests] only the plugin manager can install or remove plugins") >= 0)
                refusals++;
        array<string> c = {Is(refusals == 5, refusals + " of 5 calls refused (only the plugin manager may)"),
                           Is(!Plugins::ManagerShown(), "Plugins::ManagerShown false (not opened)")};
        return All(c);
    });
    Add("core", "Plugins::OpenFolder", "Plugins::OpenFolder", function() {
        return "SKIP: opens a File Explorer window on the player's screen";
    });
    Add("core", "Plugins read own files", "Plugins::ReadFile,Plugins::Base64Ints", function() {
        string info = Plugins::ReadFile("info.toml");
        array<int>@ bytes = Plugins::Base64Ints("AQID", 1);
        array<int>@ shorts = Plugins::Base64Ints("//8CAA==", 2);
        array<int>@ ints = Plugins::Base64Ints("AQAAAP////8=", 4);
        array<string> c = {Is(info.findFirst("API tests") >= 0 && info.findFirst("\r") < 0, "Plugins::ReadFile(info.toml) " + info.length() + " characters"),
                           Is(Plugins::ReadFile("../plugin-manager/info.toml") == "", "Plugins::ReadFile read outside its folder (..)"),
                           Is(Plugins::ReadFile(Plugins::Folder() + "info.toml") == "", "Plugins::ReadFile took an absolute path"),
                           Is(Plugins::ReadFile("\\info.toml") == "" && Plugins::ReadFile("CON") == "" && Plugins::ReadFile("x/nul.txt") == "",
                              "Plugins::ReadFile took a leading slash or a device name"),
                           Is(Plugins::ReadFile("missing.txt") == "", "Plugins::ReadFile of a missing file not empty"),
                           Is(bytes.length() == 3 && bytes[0] == 1 && bytes[2] == 3, "Plugins::Base64Ints bytes " + bytes.length()),
                           Is(shorts.length() == 2 && shorts[0] == -1 && shorts[1] == 2, "Plugins::Base64Ints int16 " + shorts.length()),
                           Is(ints.length() == 2 && ints[0] == 1 && ints[1] == -1, "Plugins::Base64Ints int32 " + ints.length())};
        return All(c);
    });
    Add("core", "Ghosts from a file of the plugin's", "Ghosts::LoadFile,Ghosts::PrefetchFile,Ghosts::PrefetchReady", function() {
        if (step == 0)
        {
            Ghosts::PrefetchFile("ghosts_test.txt");
            step = 1;
            return WAIT;
        }
        if (!Ghosts::PrefetchReady("ghosts_test.txt"))
            return Elapsed() > 5 ? "Ghosts::PrefetchReady still false after 5 s" : WAIT;
        int n = Ghosts::LoadFile("ghosts_test.txt");
        double x = 0, y = 0, z = 0;
        bool at = Ghosts::Position(0, 1.0, x, y, z);
        array<string> c = {Is(n == 2 && Ghosts::Count() == 2, "Ghosts::LoadFile " + n + ", Count " + Ghosts::Count()),
                           Is(Ghosts::State() == "ready" && Ghosts::Leaderboard() == "local", "Ghosts::LoadFile: state '" + Ghosts::State() + "', leaderboard '" + Ghosts::Leaderboard() + "'"),
                           Is(Ghosts::Name(1) == "second" && Abs(Ghosts::Time(1) - 1.5) < 1e-9, "Ghosts::LoadFile: run 1 '" + Ghosts::Name(1) + "' " + Ghosts::Time(1)),
                           Is(at && Abs(x - 300) < 0.01 && Abs(y - 200) < 0.01 && Abs(z - 300) < 0.01, "Ghosts::LoadFile: run 0 at 1 s " + x + " " + y + " " + z),
                           Is(Ghosts::LoadFile("../plugin-manager/info.toml") == -1 && Ghosts::LoadFile("info.toml") == -1 && Ghosts::LoadFile("missing.txt") == -1,
                              "Ghosts::LoadFile took a path outside its folder or a file of another format")};
        return All(c);
    });

    Add("core", "Settings lists this plugin's", "Settings::Count,Settings::Plugin,Settings::Name,Settings::Description,Settings::Kind,Settings::Hidden,Settings::HasRange,Settings::Min,Settings::Max,Settings::Get,Settings::IsDefault", function() {
        int b = MySetting("Test switch"), n = MySetting("Test number"), t = MySetting("Test text");
        if (b < 0 || n < 0 || t < 0)
            return "Settings::Count/Settings::Plugin/Settings::Name: own settings not found among " + Settings::Count();
        array<string> c = {Is(Settings::Plugin(uint(b)) == ME, "Settings::Plugin"), Is(Settings::Description(uint(b)) == "Used by the Settings tests", "Settings::Description '" + Settings::Description(uint(b)) + "'"),
                           Is(Settings::Kind(uint(b)) == "bool" && Settings::Kind(uint(n)) == "int" && Settings::Kind(uint(t)) == "string",
                              "Settings::Kind " + Settings::Kind(uint(b)) + "/" + Settings::Kind(uint(n)) + "/" + Settings::Kind(uint(t))),
                           Is(!Settings::Hidden(uint(b)), "Settings::Hidden"), Is(Settings::HasRange(uint(n)) && !Settings::HasRange(uint(b)), "Settings::HasRange"),
                           Near(Settings::Min(uint(n)), 0, "Settings::Min"), Near(Settings::Max(uint(n)), 10, "Settings::Max"),
                           Is(Settings::Get(uint(n)) == "3", "Settings::Get '" + Settings::Get(uint(n)) + "'"),
                           Is(Settings::IsDefault(uint(t)), "Settings::IsDefault false before any change")};
        return All(c);
    });
    Add("core", "Settings choices", "Settings::Choices", function() {
        int ch = MySetting("Test choice"), t = MySetting("Test text");
        if (ch < 0 || t < 0)
            return "own choice setting not found";
        array<string>@ options = Settings::Choices(uint(ch));
        array<string> c = {Is(options.length() == 3 && options[0] == "Red" && options[2] == "Blue", "Settings::Choices " + options.length()),
                           Is(Settings::Choices(uint(t)).length() == 0, "Settings::Choices of a setting without choices not empty"),
                           Is(!Settings::Set(uint(ch), "Purple"), "Settings::Set of a value not among the choices answered true"),
                           Is(Settings::Set(uint(ch), "Blue") && TestChoice == "Blue", "Settings::Set of a choice: '" + TestChoice + "'")};
        Settings::Reset(uint(ch));
        return All(c);
    });
    Add("core", "Settings set and reset own", "Settings::Set,Settings::Reset", function() {
        int n = MySetting("Test number");
        if (step == 0)
        {
            id1 = settingsChanged;
            if (!Settings::Set(uint(n), "7"))
                return "Settings::Set on own setting answered false";
            step = 1;
            return WAIT;
        }
        if (step == 1)
        {
            if (TestNumber != 7 || Settings::Get(uint(n)) != "7" || Settings::IsDefault(uint(n)))
                return "Settings::Set: after it, the variable " + TestNumber + ", Get '" + Settings::Get(uint(n)) + "'";
            if (settingsChanged <= id1)
                return "Settings::Set did not call OnSettingsChanged";
            if (LogSince("only the plugin manager can"))
                return "Settings::Set on own setting logged a refusal warning";
            Settings::Reset(uint(n));
            step = 2;
            return WAIT;
        }
        if (TestNumber != 3 || !Settings::IsDefault(uint(n)))
            return "Settings::Reset: after it, the variable " + TestNumber;
        if (LogSince("only the plugin manager can"))
            return "Settings::Reset on own setting logged a refusal warning";
        // Only a whole, finite number is a value; one outside min/max (0..10 here) is clamped into it.
        array<string> c = {Is(!Settings::Set(uint(n), "5x") && !Settings::Set(uint(n), "nan") && !Settings::Set(uint(n), "inf") && !Settings::Set(uint(n), ""),
                              "Settings::Set took '5x', 'nan', 'inf' or '' as a number"),
                           Is(TestNumber == 3, "Settings::Set of a refused value changed the variable to " + TestNumber),
                           Is(Settings::Set(uint(n), "25") && TestNumber == 10, "Settings::Set of 25 not clamped to max 10: " + TestNumber),
                           Is(Settings::Set(uint(n), "-4") && TestNumber == 0, "Settings::Set of -4 not clamped to min 0: " + TestNumber)};
        Settings::Reset(uint(n));
        if (All(c) != PASS)
            return All(c);
        for (uint i = 0; i < Settings::Count(); i++)
            if (Settings::Plugin(i) != ME && Settings::Plugin(i) != "")
                return Is(!Settings::Set(i, Settings::Get(i)), "Settings::Set on another plugin's setting was allowed");
        return PASS;
    });

    Add("core", "Registry loads", "Registry::Refresh,Registry::State,Registry::Count,Registry::Id,Registry::Name,Registry::Description,Registry::Author,Registry::Version,Registry::Page,Registry::Icon,Registry::Listed,Registry::HostVersion", function() {
        if (step == 0)
        {
            Registry::Refresh();
            step = 1;
            return WAIT;
        }
        string state = Registry::State();
        if (state.findFirst("error") == 0)
            return "Registry::State " + state;
        if (state != "ready" || Registry::Count() == 0)
            return WAIT;
        array<string> c = {Is(Registry::Id(0) != "", "Registry::Id(0) empty"), Is(Registry::Name(0) != "", "Registry::Name(0) empty"),
                           Is(Registry::Description(0) != "", "Registry::Description(0) empty"), Is(Registry::Author(0) != "", "Registry::Author(0) empty"),
                           Is(Registry::Version(0).split(".").length() >= 2, "Registry::Version(0) '" + Registry::Version(0) + "'"),
                           Is(Registry::Page(0).findFirst("https://github.com/") == 0, "Registry::Page(0) '" + Registry::Page(0) + "'"),
                           Is(Registry::Page(99999) == "", "Registry::Page past the end is not empty"),
                           Is(Registry::Icon(0) == "" || Registry::Icon(0).findFirst(".png") > 0, "Registry::Icon(0) '" + Registry::Icon(0) + "'"),
                           Is(Registry::HostVersion().split(".").length() == 3, "Registry::HostVersion '" + Registry::HostVersion() + "'"),
                           Is(!Registry::Listed(99999), "Registry::Listed past the end is true"),
                           Is(Registry::Id(99999) == "", "Registry::Id past the end is not empty")};
        return All(c);
    }, 30);

    Add("core", "Console runs a host command", "Console::Run", function() {
        if (step == 0)
        {
            Console::Run("state");
            step = 1;
            return WAIT;
        }
        return LogSince("test: state") ? PASS : WAIT;
    }, 5);

    Add("core", "Storage keeps values", "Storage::Get,Storage::Set", function() {
        Storage::Set("api-test-key", "value 1");
        array<string> c = {Is(Storage::Get("api-test-key") == "value 1", "Storage::Get after Storage::Set '" + Storage::Get("api-test-key") + "'"),
                           Is(Storage::Get("no-such-key", "fallback") == "fallback", "Storage::Get of a missing key without its fallback"),
                           Is(Storage::Get("no-such-key") == "", "Storage::Get: default fallback not empty")};
        Storage::Set("api-test-key", "");
        return All(c);
    });

    Add("core", "Input keys from the host", "Input::Pressed,Input::Down,Input::AnyPressed,Input::Name", function() {
        // The host's test hooks stand in for the keyboard: "press" reports a key pressed for one frame, "hold" held.
        if (step == 0)
        {
            Console::Run("press 71");
            step = 1;
            return WAIT;
        }
        if (step == 1)
        {
            if (!Input::Pressed(Input::Key::G))
                return Elapsed() > 2 ? "Input::Pressed(G) never true after a simulated press" : WAIT;
            if (Input::AnyPressed() != Input::Key::G)
                return "Input::AnyPressed " + Input::Name(Input::AnyPressed()) + ", want G";
            Console::Run("hold 72 1");
            step = 2;
            return WAIT;
        }
        if (step == 2)
        {
            if (!Input::Down(Input::Key::H))
                return Elapsed() > 4 ? "Input::Down(H) never true while held" : WAIT;
            Console::Run("hold 72 0");
            step = 3;
            return WAIT;
        }
        if (Input::Down(Input::Key::H))
            return Elapsed() > 6 ? "Input::Down(H) still true after release" : WAIT;
        array<string> c = {Is(Input::Name(Input::Key::G) == "G", "Input::Name(G) '" + Input::Name(Input::Key::G) + "'"),
                           Is(Input::Name(Input::Key::Space) == "Space", "Input::Name(Space)"), Is(Input::Name(Input::Key::PadA) == "PadA", "Input::Name(PadA)")};
        return All(c);
    });
    Add("core", "Input mouse and wheel", "Input::MousePosition,Input::Wheel", function() {
        // Where the real mouse is isn't up to the test: only that the answers are sane.
        float x = -1, y = -1;
        bool got = Input::MousePosition(x, y);
        float wheel = Input::Wheel();
        float sw = 0, sh = 0;
        bool sized = UI::ScreenSize(sw, sh);
        // True only over the game: inside the screen, from 0 to its size.
        array<string> c = {Is(!got || (x >= 0 && y >= 0 && (!sized || (x < sw && y < sh))), "Input::MousePosition " + x + "," + y + " true outside the screen " + sw + "x" + sh),
                           Is(wheel == wheel && wheel > -1000 && wheel < 1000, "Input::Wheel " + wheel)};
        return All(c);
    });
    Add("core", "Plugins::ListFiles", "Plugins::ListFiles", function() {
        array<string>@ root = Plugins::ListFiles();
        array<string>@ skies = Plugins::ListFiles("skies");
        array<string>@ bad = Plugins::ListFiles("../");
        array<string> c = {Is(root.find("info.toml") >= 0, "Plugins::ListFiles() has no info.toml"),
                           Is(root.find("main.as") >= 0, "Plugins::ListFiles() has no main.as"),
                           Is(skies.length() == 0, "Plugins::ListFiles('skies') found files in an absent folder"),
                           Is(bad.length() == 0, "Plugins::ListFiles('../') not empty")};
        return All(c);
    });
    Add("core", "Sky panorama state", "Sky::SetPanorama,Sky::SetExposure,Sky::SetTint,Sky::SetRadius,Sky::SetYaw,Sky::Clear", function() {
        string folder = Plugins::Folder();
        array<string> c = {
            Is(Sky::SetPanorama(folder + "test.png", folder + "cube.obj", "/Game/Mods/api_tests/M_Sky.M_Sky"), "Sky::SetPanorama false"),
            Is(!Sky::SetPanorama(folder + "missing.png", folder + "cube.obj", "/Game/Mods/api_tests/M_Sky.M_Sky"), "Sky::SetPanorama with a missing image true"),
            Is(!Sky::SetPanorama(folder + "test.png", folder + "cube.obj", "/Game/Other/M_Sky.M_Sky"), "Sky::SetPanorama outside /Game/Mods/ true"),
            Is(!Sky::SetPanorama(folder + "test.png", folder + "main.as", "/Game/Mods/api_tests/M_Sky.M_Sky"), "Sky::SetPanorama with a file that isn't a mesh true"),
            Is(Sky::SetExposure(1.25), "Sky::SetExposure false"), Is(!Sky::SetExposure(-1), "Sky::SetExposure(-1) true"),
            Is(Sky::SetTint(0.8, 0.9, 1.1), "Sky::SetTint false"),
            Is(Sky::SetRadius(20000), "Sky::SetRadius false"), Is(!Sky::SetRadius(0), "Sky::SetRadius(0) true"),
            Is(Sky::SetYaw(45), "Sky::SetYaw false")};
        Sky::Clear();
        c.insertLast(Is(!Sky::SetExposure(1), "Sky::SetExposure after Sky::Clear true"));
        return All(c);
    });
}

// --- UI ---------------------------------------------------------------------------------------------------------------------
UI::Text@ uText;
UI::Text@ uPlaced;
UI::Rect@ uRect;
UI::Button@ uButton;
UI::Button@ uIcon;
UI::Slider@ uSlider;
UI::Dropdown@ uDrop;
UI::TextArea@ uArea;
UI::TextInput@ uInput;
UI::Image@ uImage;
UI::CheckBox@ uCheck;
UI::FooterButton@ uFooter;
UI::Panel@ uPanel;
UI::FooterButton@ uPanelButton;
int uView = 0;

void RegisterUi()
{
    Add("ui", "UI screen and cursor", "UI::ScreenSize,UI::FooterHeight,UI::CursorShown,UI::SetCursorVisible", function() {
        if (step == 0)
        {
            float w = 0, h = 0;
            if (!UI::ScreenSize(w, h) || w < 100 || h < 100)
                return "UI::ScreenSize " + w + "x" + h;
            if (UI::FooterHeight() < 0 || UI::FooterHeight() > h / 2)
                return "UI::FooterHeight " + UI::FooterHeight();
            UI::SetCursorVisible(true);
            step = 1;
            return WAIT;
        }
        if (!UI::CursorShown())
            return Elapsed() > 3 ? "UI::CursorShown false after UI::SetCursorVisible(true)" : WAIT;
        UI::SetCursorVisible(false);
        return PASS;
    });
    Add("ui", "UI window with every widget", "UI::CreateWindow,Window.SetAnchor,Window.SetPivot,Window.SetOffset,Window.SetBackground,Window.SetCornerRadius,Window.visible,Window.AddText,Window.AddButton,Window.AddIconButton,Window.AddSlider,Window.AddDropdown,Window.AddSpace,Window.NewRow,Window.AddCheckBox,Window.AddImage,Window.AddTextArea,Window.AddTextInput,Window.AddTextAt,Window.AddRect,Window.zOrder,Window.SetBlocksClicks,Dropdown.AddOption", function() {
        if (step == 0)
        {
            @win = UI::CreateWindow();
            win.SetAnchor(0.5f, 0.5f);
            win.SetPivot(0.5f, 0.5f);
            win.SetOffset(0, 0);
            win.SetBackground(0.1f, 0.1f, 0.2f, 0.9f);
            win.SetCornerRadius(8);
            win.zOrder = 150;
            win.SetBlocksClicks(true);
            @uText = win.AddText("api text one", 18);
            win.AddSpace(10);
            @uButton = win.AddButton("api button");
            @uIcon = win.AddIconButton("play");
            win.NewRow();
            @uSlider = win.AddSlider(200);
            @uDrop = win.AddDropdown(120);
            uDrop.AddOption("apifirst");
            uDrop.AddOption("apisecond");
            uDrop.AddOption("apithird");
            @uCheck = win.AddCheckBox("api check", 16);
            win.NewRow();
            @uImage = win.AddImage(Plugins::Folder() + "test.png", 64, 32);
            @uArea = win.AddTextArea(300, 60, 14);
            uArea.text = "api area line";
            @uInput = win.AddTextInput(200, "api hint", 16);
            @uPlaced = win.AddTextAt("api placed", 14, 10, 150);
            @uRect = win.AddRect(10, 170, 50, 8);
            win.visible = true;
            step = 1;
            return WAIT;
        }
        if (step == 1)
        {
            if (Elapsed() < 1)
                return WAIT;
            Console::Run("state");
            step = 2;
            return WAIT;
        }
        string line = ScreenState();
        if (line == "")
            return WAIT;
        array<string> c = {Is(line.findFirst("window=shown") >= 0, "UI::CreateWindow/Window.visible: the window is not shown"),
                           Is(line.findFirst("text[api text one]") >= 0, "Window.AddText: its text is not on screen"),
                           Is(line.findFirst("text[api placed]") >= 0, "Window.AddTextAt: the placed text is not on screen"),
                           Is(win.visible && win.zOrder == 150, "Window.zOrder/Window.visible read back wrong")};
        return All(c);
    });
    Add("ui", "UI fonts and gaps", "Text.SetFont,Text.SetFill,Window.SetPadding,Window.SetRowGap,Text.SetGapBefore,Button.SetGapBefore,Slider.SetGapBefore,Dropdown.SetGapBefore,TextArea.SetGapBefore,TextInput.SetGapBefore,Image.SetGapBefore,CheckBox.SetGapBefore", function() {
        if (win is null)
            return "no window (the widget test failed)";
        if (step == 0)
        {
            mark = Log::LineCount();        // (SetFont applies at once since host 0.25.0: its warning comes now)
            uText.visible = true;
            uText.text = "api font text";
            uText.SetFont("/Game/UI/Fonts/CocogoosePro.CocogoosePro");
            uText.SetFill(true);
            uPlaced.SetFont("/Engine/EngineFonts/Roboto.Roboto");     // not a font of the game's: refused
            win.SetPadding(14, 8);
            win.SetRowGap(0);
            uText.SetGapBefore(18);
            uButton.SetGapBefore(10);
            uSlider.SetGapBefore(10);
            uDrop.SetGapBefore(10);
            uArea.SetGapBefore(10);
            uInput.SetGapBefore(10);
            uImage.SetGapBefore(10);
            uCheck.SetGapBefore(-1);                                  // negative: the host's default back
            t0 = Host::Time();
            step = 1;
            return WAIT;
        }
        if (step == 1)
        {
            if (Elapsed() < 1)
                return WAIT;
            Console::Run("state");
            step = 2;
            return WAIT;
        }
        string line = ScreenState();
        if (line == "")
            return WAIT;
        array<string> c = {Is(line.findFirst("text[api font text]") >= 0, "Text.SetFont/SetFill: the text is not on screen after the rebuild"),
                           Is(LogSince("not a font of the game's: /Engine/EngineFonts/Roboto.Roboto"), "Text.SetFont: a path outside /Game/ was not refused")};
        win.SetPadding(-1, -1);
        win.SetRowGap(-1);
        uText.SetFill(false);
        return All(c);
    });
    Add("ui", "UI window font, button and dropdown styles", "Window.SetFont,Button.SetFont,Button.SetTextColor,Button.SetCornerRadius,Button.SetSize,Dropdown.SetStyle,Dropdown.hovered", function() {
        if (win is null)
            return "no window (the widget test failed)";
        if (step == 0)
        {
            mark = Log::LineCount();
            win.SetFont("/Game/UI/Fonts/CocogoosePro.CocogoosePro", "Regular");
            uText.SetFont("/Game/UI/Fonts/CocogoosePro.CocogoosePro", "Semilight");
            uButton.SetFont("/Game/UI/Fonts/NoSuchFont.NoSuchFont", "Bold");   // not a font of the game's: refused
            uButton.SetTextColor(0.434f, 0.839f, 0, 1);
            uButton.SetCornerRadius(12);
            uIcon.SetCornerRadius(20);
            uIcon.SetSize(40, 40);
            uDrop.SetStyle(0, 0, 0, 0.9f, 0.2f, 0.2f, 0.2f, 1, 1, 1, 0.434f, 0.839f, 0);
            t0 = Host::Time();
            step = 1;
            return WAIT;
        }
        if (step == 1)
        {
            if (Elapsed() < 1)
                return WAIT;
            Console::Run("state");
            step = 2;
            return WAIT;
        }
        string line = ScreenState();
        if (line == "")
            return WAIT;
        array<string> c = {Is(line.findFirst("window=shown") >= 0 && line.findFirst("text[api") >= 0, "Window.SetFont/Button styles: the window is not on screen after the rebuild"),
                           Is(LogSince("not a font of the game's: /Game/UI/Fonts/NoSuchFont.NoSuchFont"), "Button.SetFont: a path that isn't a font was not refused"),
                           Is(!uDrop.hovered, "Dropdown.hovered true with the mouse away from it")};
        win.SetFont("");
        uText.SetFont("");
        uButton.SetFont("");
        return All(c);
    });
    Add("ui", "UI icon button picture fill and inset", "Button.SetIconFill,Button.SetIconInset", function() {
        if (win is null)
            return "no window (the widget test failed)";
        if (step == 0)
        {
            uIcon.icon = Plugins::Folder() + "test.png";
            uIcon.SetSize(48, 30);
            uIcon.SetIconFill(true);
            uIcon.SetIconInset(3);
            t0 = Host::Time();
            step = 1;
            return WAIT;
        }
        if (step == 1)
        {
            if (Elapsed() < 1)
                return WAIT;
            Console::Run("state");
            step = 2;
            return WAIT;
        }
        string line = ScreenState();
        if (line == "")
            return WAIT;
        array<string> c = {Is(line.findFirst("window=shown") >= 0, "Button.SetIconFill/SetIconInset: the window is not on screen after the rebuild")};
        uIcon.SetIconFill(false);
        uIcon.SetIconInset(0);
        uIcon.SetSize(40, 40);
        uIcon.icon = "play";
        return All(c);
    });
    Add("ui", "UI text", "Text.text,Text.SetColor,Text.size,Text.SetWidth,Text.SetWrap,Text.SetAlign,Text.visible,Text.SetPosition,Rect.SetRect,Rect.SetColor,Rect.visible", function() {
        if (win is null)
            return "no window (the widget test failed)";
        if (step == 0)
        {
            uText.text = "api text two";
            uText.SetColor(1, 0.5f, 0.2f, 1);
            uText.size = 20;
            uText.SetWidth(250);
            uText.SetWrap(true);
            uText.SetAlign(1);
            uPlaced.SetPosition(20, 150);
            uRect.SetRect(20, 172, 80, 8);
            uRect.SetColor(0.2f, 0.9f, 0.3f, 1);
            step = 1;
            return WAIT;
        }
        if (step == 1)
        {
            if (Elapsed() < 1)
                return WAIT;
            mark = Log::LineCount();
            Console::Run("state");
            step = 2;
            return WAIT;
        }
        if (step == 2)
        {
            string line = ScreenState();
            if (line == "")
                return WAIT;
            if (line.findFirst("text[api text two]") < 0)
                return "Text.text: the changed text is not on screen";
            if (uText.text != "api text two" || uText.size != 20)
                return "Text.text/Text.size read back '" + uText.text + "' " + uText.size;
            uText.visible = false;
            uRect.visible = false;
            if (uText.visible || uRect.visible)
                return "Text.visible/Rect.visible read back true after hiding";
            mark = Log::LineCount();
            t0 = Host::Time();
            step = 3;
            return WAIT;
        }
        if (step == 3)
        {
            if (Elapsed() < 1)
                return WAIT;
            Console::Run("state");
            step = 4;
            return WAIT;
        }
        string after = ScreenState();
        if (after == "")
            return WAIT;
        uText.visible = true;
        uRect.visible = true;
        return Is(after.findFirst("text[api text two]") < 0, "Text.visible: the hidden text is still on screen");
    });
    Add("ui", "UI button click", "Button.Clicked,Button.hovered,Button.SetBackground,Button.label,Button.icon,Button.visible", function() {
        if (win is null)
            return "no window";
        if (step == 0)
        {
            uButton.SetBackground(0.3f, 0.3f, 0.6f, 1);
            uButton.label = "api button two";
            uIcon.icon = "pause";
            if (uButton.Clicked())
                return "Button.Clicked true before any click";
            step = 1;
            return WAIT;
        }
        if (step == 1)
        {
            if (Elapsed() < 0.5)
                return WAIT;
            Console::Run("click api button two");
            step = 2;
            return WAIT;
        }
        if (!uButton.Clicked())
            return WAIT;
        if (uButton.Clicked())
            return "Button.Clicked stayed true (it should be taken once)";
        if (uButton.hovered)
            Log::Info("the button reads as hovered (the real mouse is over it)");
        uButton.visible = false;
        bool hidden = !uButton.visible;
        uButton.visible = true;
        return Is(hidden, "Button.visible read back true after hiding");
    }, 10);
    Add("ui", "UI slider", "Slider.value,Slider.dragging,Slider.visible", function() {
        if (win is null)
            return "no window";
        if (step == 0)
        {
            uSlider.value = 0.25f;
            if (Abs(uSlider.value - 0.25f) > 0.001)
                return "Slider.value read back " + uSlider.value;
            uSlider.value = 2;
            if (uSlider.value != 1)
                return "Slider.value above 1 kept as " + uSlider.value;
            step = 1;
            return WAIT;
        }
        if (step == 1)
        {
            if (Elapsed() < 0.5)
                return WAIT;
            Console::Run("slider 0.6");
            step = 2;
            return WAIT;
        }
        if (Abs(uSlider.value - 0.6f) > 0.01)
            return WAIT;
        return Is(uSlider.visible, "Slider.visible false");
    }, 10);
    Add("ui", "UI dropdown", "Dropdown.selected,Dropdown.Changed,Dropdown.ClearOptions,Dropdown.visible", function() {
        if (win is null)
            return "no window";
        if (step == 0)
        {
            uDrop.Changed();                            // nothing left over: from here only the player's pick counts
            uDrop.selected = 1;
            if (uDrop.selected != 1)
                return "Dropdown.selected read back " + uDrop.selected;
            uDrop.selected = 9;
            if (uDrop.selected != 1)
                return "Dropdown.selected: an index past the options was taken";
            step = 1;
            return WAIT;
        }
        if (step == 1)
        {
            if (Elapsed() < 0.5)
                return WAIT;
            if (uDrop.Changed())
                return "Dropdown.Changed true after setting Dropdown.selected from code";
            Console::Run("select apifirst 2");
            step = 2;
            return WAIT;
        }
        if (step == 2)
        {
            if (!uDrop.Changed())
                return WAIT;
            if (uDrop.selected != 2)
                return "Dropdown.selected " + uDrop.selected + " after choosing the third";
            uDrop.ClearOptions();
            if (uDrop.selected != -1)
                return "Dropdown.selected " + uDrop.selected + " after ClearOptions (want -1)";
            uDrop.AddOption("api only");
            step = 3;
            return WAIT;
        }
        return Is(uDrop.visible, "Dropdown.visible false");
    }, 10);
    Add("ui", "UI check box", "CheckBox.checked,CheckBox.Changed,CheckBox.SetColor,CheckBox.visible", function() {
        if (win is null)
            return "no window";
        if (step == 0)
        {
            uCheck.SetColor(0.9f, 0.2f, 0.2f, 1);
            uCheck.Changed();                           // nothing left over: from here only the click counts
            uCheck.checked = false;
            step = 1;
            return WAIT;
        }
        if (step == 1)
        {
            if (Elapsed() < 0.5)
                return WAIT;
            if (uCheck.Changed())
                return "CheckBox.Changed true after setting CheckBox.checked from code";
            Console::Run("click api check");
            step = 2;
            return WAIT;
        }
        if (!uCheck.Changed())
            return WAIT;
        if (!uCheck.checked)
            return "CheckBox.checked false after a click";
        uCheck.visible = false;
        bool hidden = !uCheck.visible;
        uCheck.visible = true;
        return Is(hidden, "CheckBox.visible read back true after hiding");
    }, 10);
    Add("ui", "UI text input", "TextInput.Submitted,TextInput.text,TextInput.typed,TextInput.focused,TextInput.Focus,TextInput.Submit,TextInput.value,TextInput.clearOnSubmit,TextInput.readOnly,TextInput.visible", function() {
        if (win is null)
            return "no window";
        if (step == 0)
        {
            uInput.clearOnSubmit = false;
            uInput.readOnly = false;
            step = 1;
            return WAIT;
        }
        if (step == 1)
        {
            if (Elapsed() < 0.5)
                return WAIT;
            Console::Run("type @api hint|typed words");
            step = 2;
            return WAIT;
        }
        if (step == 2)
        {
            if (uInput.typed != "typed words")
                return WAIT;
            Console::Run("submit @api hint|sent words");
            step = 3;
            return WAIT;
        }
        if (step == 3)
        {
            if (!uInput.Submitted())
                return WAIT;
            if (uInput.text != "sent words")
                return "TextInput.text '" + uInput.text + "' after a submit";
            uInput.value = "set words";
            uInput.Submit();
            step = 4;
            t0 = Host::Time();
            return WAIT;
        }
        if (step == 4)
        {
            if (!uInput.Submitted())
                return Elapsed() > 3 ? "TextInput.Submit after setting TextInput.value was not submitted" : WAIT;
            if (uInput.text != "set words")
                return "TextInput.text '" + uInput.text + "' after TextInput.value + TextInput.Submit";
            // clearOnSubmit: the box empties after a submit, and what's typed with it (the box has no focus here)
            uInput.clearOnSubmit = true;
            uInput.value = "cleared words";
            uInput.Submit();
            step = 5;
            t0 = Host::Time();
            return WAIT;
        }
        if (step == 5)
        {
            if (!uInput.Submitted())
                return Elapsed() > 3 ? "TextInput.Submit with clearOnSubmit was not submitted" : WAIT;
            if (uInput.text != "cleared words")
                return "TextInput.text '" + uInput.text + "' after a submit with clearOnSubmit";
            if (uInput.typed != "")
                return "TextInput.typed '" + uInput.typed + "' after a submit with clearOnSubmit (want empty)";
            uInput.clearOnSubmit = false;
            uInput.Focus();
            step = 6;
            t0 = Host::Time();
            return WAIT;
        }
        if (step == 6)
        {
            // Keyboard focus needs the game's window to be the active one; without it, Focus() can't take effect.
            if (!uInput.focused && Elapsed() < 2)
                return WAIT;
            bool focused = uInput.focused;
            uInput.readOnly = true;
            uInput.visible = false;
            bool hidden = !uInput.visible;
            uInput.visible = true;
            uInput.readOnly = false;
            if (!hidden)
                return "TextInput.visible read back true after hiding";
            return focused ? PASS : "SKIP: focus needs the game to be the active window (Focus() was called)";
        }
        return PASS;
    }, 15);
    Add("ui", "UI text input clear button", "TextInput.clearButton,TextInput.Cleared", function() {
        // The x is clicked by the player; here: a box with one builds, and Cleared() stays false until it's clicked.
        if (step == 0)
        {
            @clearWin = UI::CreateWindow();
            @clearInput = clearWin.AddTextInput(200, "api clear");
            clearInput.clearButton = true;
            clearInput.value = "words";
            step = 1;
            return WAIT;
        }
        if (Elapsed() < 0.5)
            return WAIT;
        bool cleared = clearInput.Cleared();
        clearWin.visible = false;
        return Is(!cleared, "TextInput.Cleared true without a click");
    }, 5);
    Add("ui", "UI text area and image", "TextArea.text,TextArea.visible,Image.path,Image.visible", function() {
        if (win is null)
            return "no window";
        uArea.text = "api area two";
        uImage.path = Plugins::Folder() + "test.png";
        array<string> c = {Is(uArea.text == "api area two", "TextArea.text '" + uArea.text + "'"),
                           Is(uImage.path.findFirst("test.png") > 0, "Image.path '" + uImage.path + "'"),
                           Is(uArea.visible && uImage.visible, "TextArea.visible/Image.visible false")};
        return All(c);
    });
    Add("ui", "UI views, cards, sidebar and scrolling", "Window.StartView,Window.ShowView,Window.ClearView,Window.SetScrolling,Window.StartSidebar,Window.StartMain,Window.StartHeader,Window.StartCard,Window.EndCard,Window.SetCardBackground,Window.CardClicked,Window.SetCardStyle,Button.SetTooltip", function() {
        if (step == 0)
        {
            UI::Window@ w = UI::CreateWindow();
            w.SetAnchor(0, 0);
            w.SetPivot(0, 0);
            w.SetOffset(40, 40);
            w.StartHeader();
            w.AddText("api header", 16);
            w.StartSidebar(100);
            w.AddText("api side", 14);
            w.StartMain();
            w.SetCardBackground(0.2f, 0.2f, 0.25f, 1);
            w.StartCard();
            w.AddText("api card", 14);
            w.EndCard();
            uCard = w.StartCard(true);
            w.SetCardStyle(uCard, 0, 0, 0, 0, 0, 2);
            w.AddText("api clickable card", 14);
            w.AddButton("api card button").SetTooltip("api tooltip");
            w.EndCard();
            @uCardWin = w;
            uView = w.StartView();
            w.AddText("api second view", 14);
            w.SetScrolling(uView, true);
            w.StartView();                              // a view that isn't shown: its text must not be on screen
            w.AddText("api hidden view", 14);
            w.ShowView(uView);
            w.ClearView(uView);
            w.AddText("api second view", 14);        // refilled after clearing: the view shows what it has now
            id1 = uView;
            step = 1;
            return WAIT;
        }
        if (step == 1)
        {
            if (Elapsed() < 1)
                return WAIT;
            Console::Run("state");
            step = 2;
            return WAIT;
        }
        string line = ScreenState();
        if (line == "")
            return WAIT;
        array<string> c = {Is(id1 > 0, "Window.StartView answered " + id1), Is(line.findFirst("text[api second view]") >= 0, "Window.ShowView: the shown view's text is not on screen"),
                           Is(line.findFirst("text[api hidden view]") < 0, "Window.ShowView: a view that isn't shown has its text on screen"),
                           Is(uCard > 0 && !uCardWin.CardClicked(uCard) && !uCardWin.CardClicked(-1) && !uCardWin.CardClicked(9999), "Window.CardClicked of a card nobody clicked (card " + uCard + ")"),
                           Is(line.findFirst("text[api clickable card]") >= 0, "Window.StartCard(true): its text is not on screen"),
                           Is(line.findFirst("text[api card]") >= 0 && line.findFirst("text[api side]") >= 0 && line.findFirst("text[api header]") >= 0,
                              "Window.StartHeader/Window.StartSidebar/Window.StartCard: their text is not on screen")};
        return All(c);
    });
    Add("ui", "UI window placement", "Window.SetRect,Window.SetScreenSize,Window.movable,UI::HasMovable,UI::ResetPositions,Window.DockInEditorDetails", function() {
        // A window sized to the screen (fractions of it) can't be dragged, so it doesn't count for HasMovable.
        UI::Window@ sized = UI::CreateWindow();
        sized.SetScreenSize(0.5f, 0.4f);
        sized.AddText("api sized window", 14);
        sized.movable = true;
        if (UI::HasMovable(ME))
            return "UI::HasMovable true with only a screen-sized window (SetScreenSize) movable";
        sized.visible = false;
        UI::Window@ w = UI::CreateWindow();
        w.SetRect(100, 100, 300, 120);
        w.AddText("api placed window", 14);
        w.movable = true;
        if (!w.movable)
            return "Window.movable read back false";
        if (!UI::HasMovable(ME))
            return "UI::HasMovable false with a movable window";
        UI::ResetPositions(ME);
        UI::Window@ docked = UI::CreateWindow();
        docked.DockInEditorDetails();
        docked.AddText("api docked", 14);
        return PASS;
    });
    Add("ui", "UI window hovered", "Window.hovered", function() {
        if (step == 0)
        {
            @hoverWin = UI::CreateWindow();
            hoverWin.SetRect(100, 100, 300, 120);
            hoverWin.AddText("api hover window", 14);
            Console::Run("mouseat 250 160");                           // where plugins see the mouse: inside it
            step = 1;
            return WAIT;
        }
        if (step == 1)
        {
            if (Elapsed() < 1)
                return WAIT;
            bool over = hoverWin.hovered;
            Console::Run("mouseat 900 600");                           // well away from it
            t0 = Host::Time();
            d1 = over ? 1 : 0;
            step = 2;
            return WAIT;
        }
        if (Elapsed() < 0.5)
            return WAIT;
        bool away = !hoverWin.hovered;
        hoverWin.visible = false;
        bool hidden = !hoverWin.hovered;
        Console::Run("mouseat off");
        array<string> c = {Is(d1 == 1, "Window.hovered false with the mouse over the window"), Is(away, "Window.hovered true with the mouse away from the window"),
                           Is(hidden, "Window.hovered true for a hidden window")};
        return All(c);
    });
    Add("ui", "UI footer button and panel", "UI::AddFooterButton,FooterButton.Clicked,FooterButton.hovered,FooterButton.label,UI::CreatePanel,Panel.Clear,Panel.AddLine,Panel.title,Panel.visible,Panel.AddButton", function() {
        if (step == 0)
        {
            @uFooter = UI::AddFooterButton("api footer");
            @uPanel = UI::CreatePanel();
            uPanel.title = "api panel";
            uPanel.AddLine("a line");
            uPanel.Clear();
            uPanel.AddLine("api panel line");
            @uPanelButton = uPanel.AddButton("api panel button");
            uPanel.visible = true;
            if (!uPanel.visible)
                return "Panel.visible read back false";
            step = 1;
            return WAIT;
        }
        if (step == 1)
        {
            if (Elapsed() < 1.5)
                return WAIT;
            if (!LogSince("footer button 'api footer' placed"))
                return Elapsed() > 6 ? "UI::AddFooterButton: the footer button was not placed" : WAIT;
            Console::Run("click api footer");
            step = 2;
            return WAIT;
        }
        if (step == 2)
        {
            if (!uFooter.Clicked())
                return WAIT;
            uFooter.label = "api footer two";
            if (uFooter.hovered)
                Log::Info("the footer button reads as hovered (the real mouse is over it)");
            Console::Run("click api panel button");
            step = 3;
            return WAIT;
        }
        if (!uPanelButton.Clicked())
            return WAIT;
        uPanel.visible = false;
        return PASS;
    }, 15);
}

// --- customize: Cosmetics ----------------------------------------------------------------------------------------------------
string wornBall = "", wornHat = "", wornBfx = "";
string wornArms;

void RegisterCustomize()
{
    Add("customize", "Cosmetics add", "Cosmetics::AddBall,Cosmetics::AddHat,Cosmetics::AddBfx,Cosmetics::Count", function() {
        int balls = Cosmetics::Count(Cosmetics::Ball), hats = Cosmetics::Count(Cosmetics::Hat), bfx = Cosmetics::Count(Cosmetics::Bfx);
        string f = Plugins::Folder();
        array<string> c = {Is(Cosmetics::AddBall("api-tests.ball", "api ball", f + "test.png", f + "test.png"), "Cosmetics::AddBall with an image answered false"),
                           Is(Cosmetics::AddBall("api-tests.model", "api model", "", "", f + "cube.obj"), "Cosmetics::AddBall with a 3D model file answered false"),
                           Is(Cosmetics::AddBall("api-tests.shapes", "api shapes", "", "", f + "shapes.txt"), "Cosmetics::AddBall with a text model answered false"),
                           Is(!Cosmetics::AddBall("api-tests.bad", "api bad", "C:/Windows/win.ini"), "Cosmetics::AddBall with a file outside the plugins folder answered true"),
                           Is(Cosmetics::AddHat("api-tests.hat", "api hat", "/Engine/BasicShapes/Cone.Cone", 0.45), "Cosmetics::AddHat answered false"),
                           Is(Cosmetics::AddBfx("api-tests.bfx", "api bfx", "/Game/Art/DataAssets/GoalExplosions/Fire1/DA_Fire1.DA_Fire1", 1.2), "Cosmetics::AddBfx answered false"),
                           Is(Cosmetics::Count(Cosmetics::Ball) == balls + 3, "Cosmetics::Count(Ball) " + balls + " -> " + Cosmetics::Count(Cosmetics::Ball) + ", want +3"),
                           Is(Cosmetics::Count(Cosmetics::Hat) == hats + 1, "Cosmetics::Count(Hat) +" + (Cosmetics::Count(Cosmetics::Hat) - hats)),
                           Is(Cosmetics::Count(Cosmetics::Bfx) == bfx + 1, "Cosmetics::Count(Bfx) +" + (Cosmetics::Count(Cosmetics::Bfx) - bfx))};
        return All(c);
    });
    Add("customize", "Cosmetics equip", "Cosmetics::Equip,Cosmetics::Equipped", function() {
        if (step == 0)
        {
            // Custom cosmetics show on the menu ball in local mode (the page opens in it); in public
            // mode it shows the game's own choice (host 0.17.0 on). The test sets the mode itself either way.
            Console::Run("cosmode local");
            wornBall = Cosmetics::Equipped(Cosmetics::Ball);
            wornHat = Cosmetics::Equipped(Cosmetics::Hat);
            wornBfx = Cosmetics::Equipped(Cosmetics::Bfx);
            if (Cosmetics::Equip(Cosmetics::Ball, "no-such-cosmetic"))
                return "Cosmetics::Equip of a missing cosmetic answered true";
            if (!Cosmetics::Equip(Cosmetics::Ball, "api-tests.model") || Cosmetics::Equipped(Cosmetics::Ball) != "api-tests.model")
                return "Cosmetics::Equipped '" + Cosmetics::Equipped(Cosmetics::Ball) + "' after Cosmetics::Equip";
            step = 1;
            return WAIT;
        }
        if (step == 1)
        {
            // The menu ball wears it: the host builds the model on it.
            if (!LogSince("cosmetics: built api-tests.model on"))
                return WAIT;
            Cosmetics::Equip(Cosmetics::Hat, "api-tests.hat");
            Cosmetics::Equip(Cosmetics::Bfx, "api-tests.bfx");
            step = 2;
            return WAIT;
        }
        if (Elapsed() < 2)
            return WAIT;
        bool hat = Cosmetics::Equipped(Cosmetics::Hat) == "api-tests.hat";
        Cosmetics::Equip(Cosmetics::Ball, wornBall);            // back to what the player wore
        Cosmetics::Equip(Cosmetics::Hat, wornHat);
        Cosmetics::Equip(Cosmetics::Bfx, wornBfx);
        Console::Run("cosmode public");
        return Is(hat, "Cosmetics::Equipped(Hat) '" + Cosmetics::Equipped(Cosmetics::Hat) + "'");
    }, 20);
    Add("customize", "Cosmetics::SetBallModel", "Cosmetics::SetBallModel", function() {
        // One worn ball: another model, none, and the first again, each on the menu ball without a new tile.
        string f = Plugins::Folder();
        if (step == 0)
        {
            Console::Run("cosmode local");
            wornBall = Cosmetics::Equipped(Cosmetics::Ball);
            id1 = Cosmetics::Count(Cosmetics::Ball);
            array<string> c = {Is(!Cosmetics::SetBallModel("no-such-ball", f + "shapes.txt"), "Cosmetics::SetBallModel of a missing ball answered true"),
                               Is(!Cosmetics::SetBallModel("api-tests.model", f + "no-such-file.txt"), "Cosmetics::SetBallModel with a missing file answered true"),
                               Is(!Cosmetics::SetBallModel("api-tests.model", f + "info.toml"), "Cosmetics::SetBallModel with a file that isn't a model answered true"),
                               Is(!Cosmetics::SetBallModel("api-tests.model", "C:/Windows/win.ini"), "Cosmetics::SetBallModel with a file outside the plugins folder answered true"),
                               Is(Cosmetics::Equip(Cosmetics::Ball, "api-tests.model"), "Cosmetics::Equip answered false")};
            string r = All(c);
            if (r != PASS)
                return r;
            step = 1;
            return WAIT;
        }
        if (step == 1)
        {
            if (!LogSince("cosmetics: built api-tests.model on"))
                return WAIT;                // the first model, still there after the refusals
            mark = Log::LineCount();
            if (!Cosmetics::SetBallModel("api-tests.model", f + "shapes.txt"))
                return "Cosmetics::SetBallModel answered false";
            step = 2;
            return WAIT;
        }
        if (step == 2)
        {
            if (!LogSince("cosmetics: built api-tests.model on"))
                return WAIT;
            if (!Cosmetics::SetBallModel("api-tests.model", ""))
                return "Cosmetics::SetBallModel with no model answered false";
            step = 3;
            t0 = Host::Time();
            return WAIT;
        }
        if (step == 3)
        {
            if (Elapsed() < 0.5)
                return WAIT;
            mark = Log::LineCount();
            if (!Cosmetics::SetBallModel("api-tests.model", f + "cube.obj"))
                return "Cosmetics::SetBallModel back to the first model answered false";
            step = 4;
            return WAIT;
        }
        if (!LogSince("cosmetics: built api-tests.model on"))
            return WAIT;
        bool kept = Cosmetics::Equipped(Cosmetics::Ball) == "api-tests.model";
        int balls = Cosmetics::Count(Cosmetics::Ball);
        Cosmetics::Equip(Cosmetics::Ball, wornBall);
        Console::Run("cosmode public");
        return All({Is(kept, "the ball was taken off by Cosmetics::SetBallModel"), Is(balls == id1, "Cosmetics::Count(Ball) " + id1 + " -> " + balls)});
    }, 20);
    Add("customize", "Cosmetics preview ball", "Cosmetics::PreviewBall", function() {
        double x, y, z, radius, facing;
        if (!Cosmetics::PreviewBall(x, y, z, radius, facing))
            return "Cosmetics::PreviewBall false with the Customize page shown";
        return Is(radius > 10 && radius < 100, "radius " + radius);
    });
    Add("customize", "Cosmetics extras", "Cosmetics::AddExtra,Cosmetics::EquipExtra,Cosmetics::EquippedExtra", function() {
        if (step == 0)
        {
            string f = Plugins::Folder();
            wornArms = Cosmetics::EquippedExtra("api-arms");
            array<string> c = {Is(Cosmetics::AddExtra("api-arms", "api-tests.arms", "api arms", f + "test.png", f + "shapes.txt"), "Cosmetics::AddExtra answered false"),
                               Is(!Cosmetics::AddExtra("Bad Slot!", "api-tests.bad-slot", "bad", f + "test.png", f + "shapes.txt"), "Cosmetics::AddExtra with a bad slot name answered true"),
                               Is(!Cosmetics::EquipExtra("api-arms", "no-such-extra"), "Cosmetics::EquipExtra of a missing extra answered true"),
                               Is(Cosmetics::EquipExtra("api-arms", "api-tests.arms") && Cosmetics::EquippedExtra("api-arms") == "api-tests.arms",
                                  "Cosmetics::EquippedExtra '" + Cosmetics::EquippedExtra("api-arms") + "' after Cosmetics::EquipExtra")};
            string failed = All(c);
            if (failed != PASS)
                return failed;
            Console::Run("cosmode local");          // extras are local only: the public preview shows the public look
            step = 1;
            return WAIT;
        }
        // The menu ball wears it: the host builds its model on the ball.
        if (!LogSince("cosmetics: built api-tests.arms on"))
            return WAIT;
        bool off = Cosmetics::EquipExtra("api-arms", "") && Cosmetics::EquippedExtra("api-arms") == "";
        Cosmetics::EquipExtra("api-arms", wornArms);
        Console::Run("cosmode public");
        return Is(off, "Cosmetics::EquipExtra(\"\") left '" + Cosmetics::EquippedExtra("api-arms") + "'");
    }, 20);
}

// --- tracks (menu): Tracks ------------------------------------------------------------------------------------------------------
void RegisterTracks()
{
    Add("tracks", "Tracks official", "Tracks::Official,Tracks::Title,Tracks::Group,Tracks::Image,Tracks::Open", function() {
        array<string>@ levels = Tracks::Official();
        if (levels.length() == 0)
            return "Tracks::Official: no official tracks";
        level = levels[0];
        array<string> c = {Is(Tracks::Title(level) != "", "Tracks::Title('" + level + "') empty"), Is(Tracks::Group(level) != "", "Tracks::Group empty"),
                           Is(Tracks::Image(level) == "" || Tracks::Image(level).findFirst("/Game/") == 0, "Tracks::Image '" + Tracks::Image(level) + "'"),
                           Is(Tracks::Title("no-such-level") == "", "Tracks::Title of a missing level not empty"),
                           // (only the refusal: the tests never open an official track)
                           Is(!Tracks::Open("no-such-level"), "Tracks::Open of a missing level answered true")};
        return All(c);
    });
    Add("tracks", "Tracks search", "Tracks::Search,Tracks::SearchState,Tracks::ResultCount,Tracks::Total,Tracks::ResultTitle,Tracks::ResultId,Tracks::ResultImage", function() {
        if (step == 0)
        {
            Tracks::Search("sky");
            step = 1;
            return WAIT;
        }
        string state = Tracks::SearchState();
        if (state.findFirst("error") == 0)
            return "Tracks::SearchState " + state;
        if (state != "done")
            return WAIT;
        if (Tracks::ResultCount() == 0)
            return "Tracks::ResultCount: no results for 'sky'";
        array<string> c = {Is(Tracks::Total() >= Tracks::ResultCount(), "Tracks::Total " + Tracks::Total() + " < ResultCount " + Tracks::ResultCount()),
                           Is(Tracks::ResultTitle(0) != "", "Tracks::ResultTitle(0) empty"), Is(parseInt(Tracks::ResultId(0)) > 0, "Tracks::ResultId(0) '" + Tracks::ResultId(0) + "'"),
                           Is(Tracks::ResultImage(99999) == "", "Tracks::ResultImage past the end not empty"), Is(Tracks::ResultTitle(99999) == "", "Tracks::ResultTitle past the end not empty")};
        return All(c);
    }, 30);
    Add("tracks", "Workshop find newest", "Workshop::Find,Workshop::State,Workshop::Count,Workshop::Total,Workshop::Id,Workshop::Title,Workshop::Author,Workshop::Description,Workshop::Tags,Workshop::Created,Workshop::Updated,Workshop::VotesUp,Workshop::VotesDown,Workshop::Score,Workshop::Plays,Workshop::Subscribers,Workshop::Favorites,Workshop::Size,Workshop::Image,Workshop::Forget", function() {
        if (step == 0)
        {
            id1 = Workshop::Find("", "new");
            if (id1 < 0)
                return "Workshop::Find answered -1";
            step = 1;
            return WAIT;
        }
        string state = Workshop::State(id1);
        if (state.findFirst("error") == 0)
            return "Workshop::State " + state;
        if (state != "done")
            return WAIT;
        if (Workshop::Count(id1) == 0)
            return "Workshop::Count: no maps";
        string id = Workshop::Id(id1, 0);
        if (step == 1)
        {
            s1 = id;
            step = 2;
        }
        // The preview downloads after the first ask.
        if (Workshop::Image(s1) == "" && Elapsed() < 15)
            return WAIT;
        array<string> c = {Is(Workshop::Count(id1) == 50, "Workshop::Count " + Workshop::Count(id1) + " on a first page of 50"),
                           Is(Workshop::Total(id1) >= Workshop::Count(id1), "Workshop::Total " + Workshop::Total(id1)),
                           Is(parseInt(id) > 0, "Workshop::Id(0) '" + id + "'"), Is(Workshop::Id(id1, 999) == "", "Workshop::Id past the end not empty"),
                           Is(Workshop::Title(id) != "", "Workshop::Title empty"), Is(parseInt(Workshop::Author(id)) > 0, "Workshop::Author '" + Workshop::Author(id) + "'"),
                           Is(Workshop::Description(id).length() < 8000, "Workshop::Description too long"),
                           Is(Workshop::Tags(id).length() < 1025, "Workshop::Tags too long"),
                           Is(Workshop::Created(id) > 1700000000, "Workshop::Created " + Workshop::Created(id)),
                           Is(Workshop::Updated(id) >= Workshop::Created(id), "Workshop::Updated " + Workshop::Updated(id) + " before Created"),
                           Is(Workshop::Created(Workshop::Id(id1, 0)) >= Workshop::Created(Workshop::Id(id1, Workshop::Count(id1) - 1)), "Workshop::Find new: not newest first"),
                           Is(Workshop::VotesUp(id) >= 0 && Workshop::VotesDown(id) >= 0, "Workshop::VotesUp/VotesDown negative"),
                           Is(Workshop::Score(id) >= 0 && Workshop::Score(id) <= 1, "Workshop::Score " + Workshop::Score(id)),
                           Is(Workshop::Plays(id) >= 0 && Workshop::Subscribers(id) >= 0 && Workshop::Favorites(id) >= 0, "Workshop::Plays/Subscribers/Favorites negative"),
                           Is(Workshop::Size(id) > 0, "Workshop::Size " + Workshop::Size(id)),
                           Is(Workshop::Image(s1) != "", "Workshop::Image still empty after 15 s"),
                           Is(Workshop::Title("1") == "", "Workshop::Title of an unknown map not empty")};
        Workshop::Forget(id1);
        c.insertLast(Is(Workshop::State(id1) == "", "Workshop::Forget: State still '" + Workshop::State(id1) + "'"));
        c.insertLast(Is(Workshop::Title(id) != "", "Workshop::Forget also forgot the map"));
        return All(c);
    }, 40);
    Add("tracks", "Workshop sorts and tags", "Workshop::Find,Workshop::State,Workshop::Count,Workshop::Tags", function() {
        if (step == 0)
        {
            if (Workshop::Find("", "no-such-sort") != -1)
                return "Workshop::Find with an unknown sort didn't answer -1";
            if (Workshop::Find("", "relevance") != -1)
                return "Workshop::Find relevance without text didn't answer -1";
            array<string> with = {"beginner"}, none;
            id1 = Workshop::Find("", "top", 1, 7, with, none);
            array<string> without = {"beginner"};
            id2 = Workshop::Find("", "trending", 1, 30, none, without);
            id3 = Workshop::Find("sky", "relevance");
            step = 1;
            return WAIT;
        }
        for (int q = 0; q < 3; q++)
        {
            int query = q == 0 ? id1 : q == 1 ? id2 : id3;
            string state = Workshop::State(query);
            if (state.findFirst("error") == 0)
                return "Workshop::State " + state;
            if (state != "done")
                return WAIT;
        }
        string bad = "";
        for (int i = 0; i < Workshop::Count(id1); i++)
            if (Workshop::Tags(Workshop::Id(id1, i)).findFirst("beginner") < 0)
                bad = "with beginner: '" + Workshop::Tags(Workshop::Id(id1, i)) + "'";
        for (int i = 0; i < Workshop::Count(id2); i++)
            if (Workshop::Tags(Workshop::Id(id2, i)).findFirst("beginner") >= 0)
                bad = "without beginner: '" + Workshop::Tags(Workshop::Id(id2, i)) + "'";
        // The top maps have been played and subscribed to: Steam's statistics came back with the query.
        bool played = false;
        for (int i = 0; i < Workshop::Count(id1); i++)
            if (Workshop::Plays(Workshop::Id(id1, i)) > 0 && Workshop::Subscribers(Workshop::Id(id1, i)) > 0)
                played = true;
        array<string> c = {Is(Workshop::Count(id1) > 0, "Workshop::Find top with beginner: no maps"), Is(Workshop::Count(id2) > 0, "Workshop::Find trending: no maps"),
                           Is(played, "Workshop::Find top: no map with Plays and Subscribers above 0"),
                           Is(Workshop::Count(id3) > 0, "Workshop::Find relevance 'sky': no maps"), Is(bad == "", "Workshop::Find tags " + bad)};
        Workshop::Forget(id1);
        Workshop::Forget(id2);
        Workshop::Forget(id3);
        return All(c);
    }, 40);
    Add("tracks", "Workshop lists, ids and names", "Workshop::FindList,Workshop::FindIds,Workshop::Me,Workshop::Name,Workshop::Author", function() {
        if (step == 0)
        {
            id1 = Workshop::Find("", "top");
            step = 1;
            return WAIT;
        }
        if (step == 1)
        {
            if (Workshop::State(id1) != "done")
                return Workshop::State(id1).findFirst("error") == 0 ? "Workshop::State " + Workshop::State(id1) : WAIT;
            s1 = Workshop::Id(id1, 0);
            if (Workshop::FindList("no-such-list") != -1)
                return "Workshop::FindList with an unknown list didn't answer -1";
            id2 = Workshop::FindList("published", Workshop::Author(s1));
            array<string> ids = {s1};
            id3 = Workshop::FindIds(ids);
            step = 2;
            return WAIT;
        }
        if (Workshop::State(id2) != "done" || Workshop::State(id3) != "done")
        {
            if (Workshop::State(id2).findFirst("error") == 0 || Workshop::State(id3).findFirst("error") == 0)
                return "Workshop::State " + Workshop::State(id2) + " / " + Workshop::State(id3);
            return WAIT;
        }
        // Steam has the author's name a moment after the first ask.
        if (Workshop::Name(Workshop::Author(s1)) == "" && Elapsed() < 20)
            return WAIT;
        string author = Workshop::Author(s1), bad = "";
        bool found = false;
        for (int i = 0; i < Workshop::Count(id2); i++)
        {
            if (Workshop::Author(Workshop::Id(id2, i)) != author)
                bad = Workshop::Id(id2, i) + " by " + Workshop::Author(Workshop::Id(id2, i));
            if (Workshop::Id(id2, i) == s1)
                found = true;
        }
        array<string> c = {Is(parseInt(Workshop::Me()) > 0, "Workshop::Me '" + Workshop::Me() + "'"),
                           Is(bad == "", "Workshop::FindList published: a map " + bad), Is(found || Workshop::Total(id2) > 50, "Workshop::FindList published: the author's map isn't there"),
                           Is(Workshop::Count(id3) == 1 && Workshop::Id(id3, 0) == s1, "Workshop::FindIds: " + Workshop::Count(id3) + " maps"),
                           Is(Workshop::Name(author) != "", "Workshop::Name of the author still empty after 20 s"),
                           Is(Workshop::Name(Workshop::Me()) != "", "Workshop::Name of yourself empty")};
        Workshop::Forget(id1);
        Workshop::Forget(id2);
        Workshop::Forget(id3);
        return All(c);
    }, 40);
    Add("tracks", "Workshop progress", "Workshop::Finished,Workshop::MyMedal,Workshop::MyBest,Workshop::MyRank,Workshop::Players", function() {
        array<string>@ finished = Workshop::Finished();
        if (finished.length() == 0)
            return "Workshop::Finished: no finished workshop maps in this save (finish one to test this)";
        if (step == 0)
        {
            id1 = Workshop::FindIds(finished);
            s1 = finished[0];
            step = 1;
            return WAIT;
        }
        if (Workshop::State(id1) != "done")
            return Workshop::State(id1).findFirst("error") == 0 ? "Workshop::State " + Workshop::State(id1) : WAIT;
        if (Workshop::MyRank(s1) == -1)
            return WAIT;
        int medal = Workshop::MyMedal(s1);
        array<string> c = {Is(medal >= 0 && medal <= 4, "Workshop::MyMedal " + medal), Is(Workshop::MyMedal("1") == -1, "Workshop::MyMedal of an unknown map " + Workshop::MyMedal("1")),
                           Is(Workshop::MyBest(s1) > 0, "Workshop::MyBest " + Workshop::MyBest(s1)), Is(Workshop::MyBest("1") == 0, "Workshop::MyBest of an unknown map"),
                           Is(Workshop::MyRank(s1) > 0, "Workshop::MyRank " + Workshop::MyRank(s1) + " on a finished map"),
                           Is(Workshop::Players(s1) >= Workshop::MyRank(s1), "Workshop::Players " + Workshop::Players(s1) + " below MyRank " + Workshop::MyRank(s1))};
        Log::Info("workshop progress: " + finished.length() + " finished; " + s1 + " medal " + medal + " best " + Workshop::MyBest(s1) + " rank " +
                  Workshop::MyRank(s1) + " of " + Workshop::Players(s1));
        Workshop::Forget(id1);
        return All(c);
    }, 40);
    Add("tracks", "Hub off screen", "Hub::Shown,Hub::Entries,Hub::Focused,Hub::FocusedAuthor,Hub::HideEntry,Hub::ListShown,Hub::View,Hub::Thumbnails,Hub::SetEntryBadge,Hub::SetAuthorButton,Hub::AuthorButtonClicked", function() {
        // The run starts on the main menu with the play page showing the game's own tracks, not the hub.
        array<string> c = {Is(!Hub::Shown(), "Hub::Shown true on the main menu"),
                           Is(!Hub::HideEntry("1", true), "Hub::HideEntry of a map not on the list answered true"),
                           Is(Hub::Focused() == "" || parseInt(Hub::Focused()) > 0, "Hub::Focused '" + Hub::Focused() + "'"),
                           Is(Hub::FocusedAuthor() == "" || parseInt(Hub::FocusedAuthor()) > 0, "Hub::FocusedAuthor '" + Hub::FocusedAuthor() + "'"),
                           Is(Hub::Entries().length() <= 50, "Hub::Entries " + Hub::Entries().length()),
                           Is(!Hub::ListShown(), "Hub::ListShown true on the main menu"),
                           Is(Hub::View() == "", "Hub::View '" + Hub::View() + "' on the main menu"),
                           Is(Hub::Thumbnails().length() == 0, "Hub::Thumbnails " + Hub::Thumbnails().length() + " on the main menu"),
                           Is(!Hub::SetEntryBadge("1", "7"), "Hub::SetEntryBadge of a map not on screen answered true")};
        Hub::SetAuthorButton("");
        c.insertLast(Is(!Hub::AuthorButtonClicked(), "Hub::AuthorButtonClicked true without a button"));
        return All(c);
    });
    Add("tracks", "Hub search", "Hub::Search,Hub::Shown,Hub::Entries,Hub::HideEntry,Window.DockInHub,Hub::ListShown,Hub::View,Hub::Thumbnails,Hub::SetEntryBadge,Hub::SetAuthorButton", function() {
        // Opens the hub (the play page's workshop side) the way its own tab does, then searches in it.
        if (step == 0)
        {
            Console::Run("hubopen");
            step = 1;
            return WAIT;
        }
        if (step == 1)
        {
            if (!Hub::Shown())
                return Elapsed() > 15 ? "Hub::Shown still false after opening the hub" : WAIT;
            @win = UI::CreateWindow();
            win.DockInHub();
            win.AddText("api tests", 16);
            if (!Hub::Search("sky", "relevance"))
                return "Hub::Search answered false";
            step = 2;
            t0 = Host::Time();
            return WAIT;
        }
        array<string>@ ids = Hub::Entries();
        if (ids.length() == 0)
            return Elapsed() > 15 ? "Hub::Entries empty 15 s after the search" : WAIT;
        if (step == 2)
        {
            if (!Hub::HideEntry(ids[0], true))
                return "Hub::HideEntry answered false for a map on the list";
            s1 = ids[0];
            step = 3;
            return WAIT;
        }
        bool stillListed = Hub::Entries().find(s1) >= 0;
        Hub::HideEntry(s1, false);
        array<string>@ shown = Hub::Thumbnails();
        bool badged = shown.length() > 0 && Hub::SetEntryBadge(shown[0], "7");
        if (shown.length() > 0)
            Hub::SetEntryBadge(shown[0], "");
        Hub::SetAuthorButton("api tests");
        Hub::SetAuthorButton("");
        win.visible = false;
        array<string> c = {Is(stillListed, "Hub::Entries left out a map Hub::HideEntry hid"),
                           Is(Hub::ListShown(), "Hub::ListShown false with the search's list on screen"),
                           Is(Hub::View() == "list", "Hub::View '" + Hub::View() + "' with the list on screen"),
                           Is(shown.find(ids[0]) >= 0, "Hub::Thumbnails left out the list's first map"),
                           Is(badged, "Hub::SetEntryBadge answered false for a map on screen")};
        return All(c);
    }, 40);
    Add("tracks", "Custom campaigns tab and screens", "Campaigns::Register,Campaigns::AddCourse,Campaigns::SetCourseInfo,Campaigns::SetCourseDetail,Campaigns::SetNote,Campaigns::SetTheme,Campaigns::Show,Campaigns::Shown,Campaigns::Opened,Campaigns::Picked,Campaigns::ListShown,Campaigns::Remove", function() {
        // A campaign makes the play page's "custom campaigns" tab; its screen is shown, a course chosen and the menu's
        // back button pressed (the host's test commands, as the clicks would), then it is removed again.
        if (step == 0)
        {
            id1 = Campaigns::Register("api test campaign", "", "a campaign of the API tests");
            if (id1 <= 0)
                return "Campaigns::Register answered " + id1;
            array<string> c = {Is(Campaigns::AddCourse(id1, "first", "") == 0, "Campaigns::AddCourse didn't answer 0"),
                               Is(Campaigns::AddCourse(id1 + 1000, "x", "") == -1, "Campaigns::AddCourse took an unknown id"),
                               Is(Campaigns::SetCourseInfo(id1, 0, "1:00.000"), "Campaigns::SetCourseInfo answered false"),
                               Is(!Campaigns::SetCourseInfo(id1, 5, "x"), "Campaigns::SetCourseInfo took a course that isn't there"),
                               Is(Campaigns::SetCourseDetail(id1, 0, "detail"), "Campaigns::SetCourseDetail answered false"),
                               Is(Campaigns::SetNote(id1, "note"), "Campaigns::SetNote answered false"),
                               Is(Campaigns::SetTheme(id1, "card=#E60012 hover=#FFC20E text=#FFF3D6 accent=#FFC20E80"), "Campaigns::SetTheme refused a valid theme"),
                               Is(!Campaigns::SetTheme(id1, "card=red"), "Campaigns::SetTheme took a colour that isn't #RRGGBB"),
                               Is(!Campaigns::SetTheme(id1, "glow=#FFFFFF"), "Campaigns::SetTheme took an unknown key"),
                               Is(!Campaigns::Shown(id1) && !Campaigns::Opened(id1) && Campaigns::Picked(id1) == -1, "the campaign looked open before it was"),
                               Is(!Campaigns::Remove(id1 + 1000), "Campaigns::Remove took an unknown id")};
            string r = All(c);
            if (r != PASS)
                return r;
            Console::Run("hubopen");            // the play page
            step = 1;
            t0 = Host::Time();
            return WAIT;
        }
        if (step == 1)
        {
            if (Elapsed() < 2)
                return WAIT;
            if (!Campaigns::Show(id1))
                return "Campaigns::Show answered false";
            step = 2;
            t0 = Host::Time();
            return WAIT;
        }
        if (step == 2)
        {
            if (!Campaigns::Shown(id1))
                return Elapsed() > 10 ? "Campaigns::Shown still false 10 s after Campaigns::Show" : WAIT;
            if (!Campaigns::Opened(id1))
                return "Campaigns::Opened false with its screen shown";
            Console::Run("campaigns pick 0");
            step = 3;
            t0 = Host::Time();
            return WAIT;
        }
        if (step == 3)
        {
            int picked = Campaigns::Picked(id1);
            if (picked != 0)
                return Elapsed() > 5 ? "Campaigns::Picked answered " + picked + " after a course was chosen" : WAIT;
            Console::Run("campaigns back");     // the menu's own back button: the campaign list
            step = 4;
            t0 = Host::Time();
            return WAIT;
        }
        if (step == 4)
        {
            if (!Campaigns::ListShown())
                return Elapsed() > 5 ? "Campaigns::ListShown still false after back on the campaign's screen" : WAIT;
            if (Campaigns::Shown(id1))
                return "Campaigns::Shown true on the list";
            if (!Campaigns::Remove(id1))
                return "Campaigns::Remove answered false";
            step = 5;
            t0 = Host::Time();
            return WAIT;
        }
        if (Campaigns::ListShown())             // the last campaign gone: no tab, no list
            return Elapsed() > 5 ? "Campaigns::ListShown still true after the last campaign was removed" : WAIT;
        return PASS;
    }, 40);
    Add("tracks", "Ghosts load a leaderboard", "Ghosts::Load,Ghosts::State,Ghosts::Leaderboard,Ghosts::Entries,Ghosts::WithoutReplay,Ghosts::Count", function() {
        if (level == "")
            return "no level from Tracks::Official";
        if (step == 0)
        {
            if (!Ghosts::Load(level, 5))
                return "Ghosts::Load answered false";
            step = 1;
            return WAIT;
        }
        string state = Ghosts::State();
        if (state.findFirst("error") == 0)
            return "State " + state;
        if (state != "ready")
            return WAIT;
        array<string> c = {Is(Ghosts::Count() >= 5, "Ghosts::Count " + Ghosts::Count() + " for the top 5 (+ own)"), Is(Ghosts::Leaderboard() != "", "Ghosts::Leaderboard empty"),
                           Is(Ghosts::Entries() > 5, "Ghosts::Entries " + Ghosts::Entries()), Is(Ghosts::WithoutReplay() >= 0, "Ghosts::WithoutReplay " + Ghosts::WithoutReplay()),
                           // the top 5 and the player's own: each loaded or without a replay, never both
                           Is(Ghosts::Count() + Ghosts::WithoutReplay() <= 6, "Ghosts::Count " + Ghosts::Count() + " + WithoutReplay " + Ghosts::WithoutReplay() + " is more than the 6 entries asked for")};
        return All(c);
    }, 60);
    Add("track", "Ghosts load the track on screen", "Ghosts::Load,Ghosts::State,Ghosts::Count", function() {
        if (step == 0)
        {
            if (!Ghosts::Load("", 5))
                return Elapsed() > 20 ? "Ghosts::Load(\"\") answered false for 20 s" : WAIT;
            step = 1;
            return WAIT;
        }
        string state = Ghosts::State();
        if (state.findFirst("error") == 0)
            return "State " + state;
        if (state != "ready")
            return WAIT;
        return Is(Ghosts::Count() >= 5, "Ghosts::Count " + Ghosts::Count());
    }, 60);
    Add("track", "Ghosts runs", "Ghosts::Name,Ghosts::Rank,Ghosts::Time,Ghosts::IsOwn,Ghosts::SampleCount,Ghosts::Sample,Ghosts::Position,Ghosts::Splits", function() {
        if (Ghosts::Count() == 0)
            return "no ghosts loaded";
        double t, x, y, z, px, py, pz;
        bool sampled = Ghosts::Sample(0, 1, t, x, y, z);
        bool placed = Ghosts::Position(0, t, px, py, pz);
        int own = 0;
        for (int i = 0; i < Ghosts::Count(); i++)
            if (Ghosts::IsOwn(i))
                own++;
        array<string> c = {Is(Ghosts::Name(0) != "", "Ghosts::Name(0) empty"), Is(Ghosts::Rank(0) >= 1, "Ghosts::Rank(0) " + Ghosts::Rank(0)),
                           Is(Ghosts::Time(0) > 1, "Ghosts::Time(0) " + Ghosts::Time(0)), Is(own <= 1, "Ghosts::IsOwn: " + own + " runs are own"),
                           Is(Ghosts::SampleCount(0) > 10, "Ghosts::SampleCount(0) " + Ghosts::SampleCount(0)),
                           Is(sampled, "Ghosts::Sample(0, 1) false"), Is(placed && Abs(px - x) < 1 && Abs(py - y) < 1 && Abs(pz - z) < 1, "Ghosts::Position at a sample's time is not the sample"),
                           Is(Ghosts::Name(99999) == "", "Ghosts::Name past the end not empty")};
        // Ghosts come in rank order, each rank once; the first is rank 1 when every entry had a replay to load.
        bool ascending = true;
        for (int i = 1; i < Ghosts::Count(); i++)
            if (Ghosts::Rank(i) <= Ghosts::Rank(i - 1))
                ascending = false;
        c.insertLast(Is(ascending, "Ghosts::Rank isn't strictly ascending"));
        c.insertLast(Is(Ghosts::WithoutReplay() > 0 || Ghosts::Rank(0) == 1, "Ghosts::Rank(0) " + Ghosts::Rank(0) + " with every entry's replay there"));
        // Splits come from the replays: one per checkpoint taken, none on a track without checkpoints.
        int withSplits = 0;
        for (int i = 0; i < Ghosts::Count(); i++)
            if (Ghosts::Splits(i).length() > 0)
                withSplits++;
        // (the finish is one of the checkpoints: a track with only a finish records no splits, measured on two)
        if (Ghosts::CheckpointCount() > 1)
            c.insertLast(Is(withSplits > 0, "Ghosts::Splits: no run has splits on a track with " + Ghosts::CheckpointCount() + " checkpoints"));
        else
            Log::Info("splits not checked: " + level + " has no checkpoints besides the finish");
        return All(c);
    });
}

// --- replay (a simulated one): Replay -----------------------------------------------------------------------------------------
void RegisterReplay()
{
    Add("replay", "Replay time", "Replay::IsActive,Replay::Time,Replay::Length,Replay::Seek,Replay::Restart", function() {
        if (step == 0)
        {
            d1 = Replay::Time();
            step = 1;
            return WAIT;
        }
        if (step == 1)
        {
            if (Elapsed() < 1)
                return WAIT;
            if (Replay::Time() <= d1)
                return "Replay::Time did not advance: " + d1 + " then " + Replay::Time();
            if (Abs(Replay::Length() - 30) > 0.01)
                return "Replay::Length " + Replay::Length() + ", want 30";
            Replay::Seek(15);
            step = 2;
            return WAIT;
        }
        if (step == 2)
        {
            if (Replay::Time() < 14.9 || Replay::Time() > 16)
                return Elapsed() > 3 ? "Replay::Time " + Replay::Time() + " after Replay::Seek(15)" : WAIT;
            Replay::Restart();
            step = 3;
            return WAIT;
        }
        if (Replay::Time() > 1.5)
            return Elapsed() > 5 ? "Replay::Time " + Replay::Time() + " after Replay::Restart" : WAIT;
        return Is(Replay::IsActive(), "Replay::IsActive false during the replay");
    }, 12);
    Add("replay", "Replay camera", "Replay::CameraMode,Replay::SetCameraMode,Replay::CameraDistance,Replay::SetCameraDistance,Replay::SeeThrough,Replay::SetSeeThrough", function() {
        int mode = Replay::CameraMode();
        double distance = Replay::CameraDistance();
        bool through = Replay::SeeThrough();
        Replay::SetCameraMode(Replay::Follow3D);
        Replay::SetCameraDistance(700);
        Replay::SetSeeThrough(!through);
        array<string> c = {Is(Replay::CameraMode() == int(Replay::Follow3D), "Replay::CameraMode " + Replay::CameraMode() + " after Replay::SetCameraMode(Follow3D)"),
                           Near(Replay::CameraDistance(), 700, "Replay::CameraDistance after Replay::SetCameraDistance", 0.5), Is(Replay::SeeThrough() == !through, "Replay::SeeThrough not changed by Replay::SetSeeThrough")};
        Replay::SetCameraMode(mode);
        Replay::SetCameraDistance(distance);
        Replay::SetSeeThrough(through);
        return All(c);
    });
    Add("replay", "Multi-ghost replay validation", "Replay::PrepareGhosts,Replay::GhostsReady,Replay::StartGhosts,Replay::StopGhosts,Replay::GhostTime,Replay::GhostCount,Replay::GhostName,Replay::GhostDuration,Replay::GhostError", function() {
        array<string> names;
        array<string> recordings;
        bool prepared = Replay::PrepareGhosts(names, recordings);
        bool started = Replay::StartGhosts();
        array<string> c = {Is(!prepared, "Replay::PrepareGhosts took an empty group"),
                           Is(!Replay::GhostsReady(), "Replay::GhostsReady true without a group"),
                           Is(!started, "Replay::StartGhosts true without a group"),
                           Is(Replay::GhostTime() == 0, "Replay::GhostTime nonzero without a group"),
                           Is(Replay::GhostCount() == 0, "Replay::GhostCount nonzero without a group"),
                           Is(Replay::GhostName(0) == "", "Replay::GhostName nonempty without a group"),
                           Is(Replay::GhostDuration(0) == -1, "Replay::GhostDuration not -1 without a group"),
                           Is(Replay::GhostError() != "", "Replay::GhostError empty after refusals")};
        Replay::StopGhosts();
        return All(c);
    });
}

// --- track (before the race): Race info, Leaderboard, Hud, Ghosts in the world, Draw, Camera --------------------------
string hudKey = "";

void RegisterTrack()
{
    Add("track", "Race::StartLocal refuses a workshop map", "Race::StartLocal", function() {
        if (level.findFirst("workshop:") != 0)
            return "SKIP: the track phase was not pointed at the workshop test map";
        return Is(!Race::StartLocal(), "Race::StartLocal accepted a workshop map");
    });
    // The track phase opens its track with OpenWorkshop (the test map), OpenLocal or Open (OpenLevel), so this covers
    // only OpenState; Tracks::Open itself is covered by its refusal in "Tracks official".
    Add("track", "The track phase's track opened", "Tracks::OpenState", function() {
        string state = Tracks::OpenState();
        return Is(Race::OnTrack() && state.findFirst("error") != 0, "the track phase's track: on track " + Race::OnTrack() + ", Tracks::OpenState '" + state + "'");
    });
    Add("track", "Race track info", "Race::OnTrack,Race::TrackKey,Race::TrackName,Race::TrackAuthor,Race::AuthorTime,Race::IsCustomTrack,Race::IsActive,Race::IsComplete,Host::MapNumber", function() {
        if (Race::AuthorTime() <= 0)
            return WAIT;
        // An official track's key is map:<level>; a workshop track's (the project's test map) custom:<id>:<name>.
        bool workshop = level.findFirst("workshop:") == 0;
        string wantKey = workshop ? "custom:" + level.substr(9) + ":" : "map:" + level;
        array<string> c = {Is(Race::OnTrack(), "Race::OnTrack false"),
                           Is(workshop ? Race::TrackKey().findFirst(wantKey) == 0 : Race::TrackKey() == wantKey, "Race::TrackKey '" + Race::TrackKey() + "', want " + wantKey),
                           Is(Race::TrackName() != "", "Race::TrackName empty"), Is(Race::TrackAuthor().length() < 200 && (!Race::IsCustomTrack() || Race::TrackAuthor() != ""), "Race::TrackAuthor '" + Race::TrackAuthor() + "' (a workshop map has its author)"),
                           Is(Race::IsCustomTrack() == workshop, "Race::IsCustomTrack " + Race::IsCustomTrack() + " on " + (workshop ? "a workshop" : "an official") + " track"),
                           Is(!Race::IsActive(), "Race::IsActive before the race"),
                           Is(!Race::IsComplete(), "Race::IsComplete before the race"), Is(Host::MapNumber() > 0, "Host::MapNumber " + Host::MapNumber())};
        return All(c);
    }, 20);
    Add("ui", "Leaderboard overall players and note", "Leaderboard::OverallPlayers,Leaderboard::SetOverallNote", function() {
        if (Leaderboard::OverallPlayers() <= 0)
            return WAIT;                    // the bar finds its board a moment after the menu shows
        Leaderboard::SetOverallNote("api note");
        Leaderboard::SetOverallNote("");
        return PASS;
    }, 30);
    Add("track", "Leaderboard players and note", "Leaderboard::Players,Leaderboard::SetTitleNote", function() {
        if (Leaderboard::Players() <= 0)
            return WAIT;
        Leaderboard::SetTitleNote("· api note");
        Leaderboard::SetTitleNote("");
        return PASS;
    }, 30);
    Add("track", "Hud parts", "Hud::Elements,Hud::Name,Hud::Label,Hud::Shown,Hud::ParentShown", function() {
        array<string>@ parts = Hud::Elements();
        if (parts.length() == 0)
            return WAIT;
        hudKey = "";
        for (uint i = 0; i < parts.length(); i++)
            if (parts[i] == "RaceUI/WBP_Leaderboard_0" && Hud::Shown(parts[i]))
                hudKey = parts[i];
        for (uint i = 0; i < parts.length() && hudKey == ""; i++)
            if (Hud::Shown(parts[i]) && Hud::ParentShown(parts[i]) && parts[i].findFirst("RaceUI/") == 0 && parts[i].findFirst("Countdown") < 0)
                hudKey = parts[i];
        array<string> c = {Is(hudKey != "", "Hud::Elements/Hud::Shown: no shown RaceUI part among " + parts.length()), Is(Hud::Name(parts[0]) != "", "Hud::Name empty"),
                           Is(Hud::Label("no/such") == "", "Hud::Label of a missing part not empty"), Is(Hud::Name("no/such") == "", "Hud::Name of a missing part not empty")};
        return All(c);
    }, 20);
    Add("track", "Hud layout", "Hud::SetLayout,Hud::ClearLayout,Hud::SetEditing,Hud::SetBlink", function() {
        // "Off" draws the part at opacity 0 (the host's "hud" command reports it); Shown stays what the game shows.
        if (hudKey == "")
            return "no HUD part";
        if (step == 0)
        {
            Hud::SetLayout(hudKey, 0.5, 0.5, 1, Hud::Off);
            step = 1;
            return WAIT;
        }
        if (step == 1)
        {
            if (Elapsed() < 1)
                return WAIT;
            mark = Log::LineCount();
            Console::Run("hud");
            step = 2;
            return WAIT;
        }
        if (step == 2)
        {
            string line = LogLineSince("hud: " + hudKey + " ");
            if (line == "")
                return WAIT;
            if (line.findFirst("opacity 0.00") < 0)
                return "Hud::SetLayout(Off): " + line;
            Hud::SetEditing(true);          // an "off" part shows faintly while editing
            step = 3;
            t0 = Host::Time();
            return WAIT;
        }
        if (step == 3)
        {
            if (Elapsed() < 1)
                return WAIT;
            mark = Log::LineCount();
            Console::Run("hud");
            step = 4;
            return WAIT;
        }
        if (step == 4)
        {
            string line = LogLineSince("hud: " + hudKey + " ");
            if (line == "")
                return WAIT;
            if (line.findFirst("opacity 0.25") < 0)
                return "Hud::SetEditing: while editing, an off part: " + line;
            Hud::SetEditing(false);
            Hud::SetBlink(hudKey);
            Hud::SetBlink("");
            Hud::ClearLayout(hudKey);
            step = 5;
            t0 = Host::Time();
            return WAIT;
        }
        if (step == 5)
        {
            if (Elapsed() < 1)
                return WAIT;
            mark = Log::LineCount();
            Console::Run("hud");
            step = 6;
            return WAIT;
        }
        string line = LogLineSince("hud: " + hudKey + " ");
        if (line == "")
            return WAIT;
        return Is(line.findFirst("opacity 1.00") >= 0, "Hud::ClearLayout: after it, " + line);
    }, 15);
    Add("track", "Hud part colour", "Hud::SetPartColor,Hud::ResetPartColor", function() {
        array<string>@ parts = Hud::Elements();
        bool found = false;
        for (uint i = 0; i < parts.length(); i++)
            found = found || parts[i] == "PlayerUI/WBP_InputVisualizer";
        if (!found)
            return "Hud::Elements: no PlayerUI/WBP_InputVisualizer part";
        if (Hud::SetPartColor("PlayerUI/WBP_InputVisualizer", "no_such_part", 1, 0, 0, 1))
            return "Hud::SetPartColor of a missing part answered true";
        if (!Hud::SetPartColor("PlayerUI/WBP_InputVisualizer", "Key_Jump", 1, 0.1f, 0.1f, 0.85f))
            return "Hud::SetPartColor(Key_Jump) answered false";
        Hud::ResetPartColor("PlayerUI/WBP_InputVisualizer", "Key_Jump");
        return PASS;
    });
    Add("track", "Hud hide the game", "Hud::HideGame", function() {
        if (step == 0)
        {
            Hud::HideGame(true);
            step = 1;
            return WAIT;
        }
        if (step == 1)
        {
            Hud::Elements();
            if (hudKey != "" && Hud::Shown(hudKey) && Hud::ParentShown(hudKey))
                return Elapsed() > 3 ? "Hud::HideGame: " + hudKey + " still shown with the game hidden" : WAIT;
            Hud::HideGame(false);
            step = 2;
            return WAIT;
        }
        return Elapsed() > 1.5 ? PASS : WAIT;
    }, 10);
    Add("track", "Ghosts on the track", "Ghosts::CheckpointCount,Ghosts::Checkpoint,Ghosts::CheckpointOrder,Ghosts::View", function() {
        if (Ghosts::Count() == 0)
            return "no ghosts loaded";
        if (Ghosts::CheckpointCount() == 0)
            return Elapsed() > 5 ? "SKIP: this track has no checkpoints (" + level + ")" : WAIT;
        int number;
        double x, y, z, pitch, yaw, fov;
        bool cp = Ghosts::Checkpoint(0, number, x, y, z);
        bool view = Ghosts::View(0, 1.0, x, y, z, pitch, yaw, fov);
        array<string> c = {Is(cp && number >= 1, "Ghosts::Checkpoint(0) " + cp + " number " + number), Is(view && fov > 10 && fov < 170, "Ghosts::View(0, 1 s) " + view + " fov " + fov)};
        if (Ghosts::CheckpointCount() > 1)
            c.insertLast(Is(Ghosts::CheckpointOrder(0).length() > 0, "Ghosts::CheckpointOrder(0) empty with " + Ghosts::CheckpointCount() + " checkpoints"));
        return All(c);
    }, 20);
    Add("track", "Ghosts balls", "Ghosts::PlayerBall,Ghosts::PlaceBall,Ghosts::ShowBallName", function() {
        int id = Ghosts::PlayerBall(0);
        if (id <= 0)
            return "Ghosts::PlayerBall(0) " + id;
        array<string> c = {Is(Ghosts::PlaceBall(id, 0, 2.0), "Ghosts::PlaceBall false"), Is(Ghosts::ShowBallName(id, true), "Ghosts::ShowBallName false"),
                           Is(!Ghosts::PlaceBall(999999, 0, 2.0), "Ghosts::PlaceBall of a missing ball true")};
        Draw::Remove(id);
        return All(c);
    });
    Add("track", "Ghosts live balls", "Ghosts::MyLook,Ghosts::LiveBall,Ghosts::MoveLiveBall", function() {
        string look = Ghosts::MyLook();
        if (look.findFirst("\"s\"") < 0)
            return "Ghosts::MyLook token: " + look;
        int id = Ghosts::LiveBall(look, "api live", true, false);
        if (id <= 0)
            return "Ghosts::LiveBall " + id;
        double x = 0, y = 0, z = 0;
        Race::BallPosition(x, y, z);
        array<string> c = {Is(Ghosts::MoveLiveBall(id, x, y, z + 80, 40, 0, 0), "Ghosts::MoveLiveBall false"),
                           Is(!Ghosts::MoveLiveBall(999999, 0, 0, 0, 0, 0, 0), "Ghosts::MoveLiveBall of a missing ball true"),
                           Is(!Race::Restart(), "Race::Restart true on a map that isn't the player's own")};
        Draw::Remove(id);
        c.insertLast(Is(!Ghosts::MoveLiveBall(id, x, y, z, 0, 0, 0), "Ghosts::MoveLiveBall of a removed ball true"));
        return All(c);
    });
    Add("track", "Ghosts crowd", "Ghosts::CrowdCreate,Ghosts::CrowdMembers,Ghosts::CrowdSkins,Ghosts::CrowdTrails,Ghosts::CrowdTrailsUpTo,Ghosts::CrowdShowTrails,Ghosts::CrowdTimes,Ghosts::CrowdPlace", function() {
        array<float> palette = {1, 0, 0, 0, 0, 1};
        int id = Ghosts::CrowdCreate(40, palette);
        if (id <= 0)
            return "Ghosts::CrowdCreate " + id;
        array<int> members;
        array<int> groups;
        array<double> offsets;
        array<bool> shown;
        for (int i = 0; i < Ghosts::Count(); i++)
        {
            members.insertLast(i);
            groups.insertLast(i % 2);
            offsets.insertLast(0);
            shown.insertLast(true);
        }
        array<string> c = {Is(Ghosts::CrowdMembers(id, members, groups), "Ghosts::CrowdMembers false"), Is(Ghosts::CrowdSkins(id), "Ghosts::CrowdSkins false"),
                           Is(Ghosts::CrowdTrails(id, 4, 0.25f), "Ghosts::CrowdTrails false"), Is(Ghosts::CrowdTrailsUpTo(id, 5), "Ghosts::CrowdTrailsUpTo false"),
                           Is(Ghosts::CrowdShowTrails(id, false), "Ghosts::CrowdShowTrails false"), Is(Ghosts::CrowdTimes(id, offsets, shown), "Ghosts::CrowdTimes false"),
                           Is(Ghosts::CrowdPlace(id, 3), "Ghosts::CrowdPlace false"), Is(!Ghosts::CrowdPlace(999999, 3), "Ghosts::CrowdPlace of a missing crowd true")};
        Draw::Remove(id);
        return All(c);
    });
    Add("track", "Ghosts real skins and crowd styles", "Ghosts::PlayerBall,Ghosts::CrowdTrailDetail,Ghosts::CrowdTrailsPending,Ghosts::CrowdTrailStyle,Ghosts::CrowdBallScale,Ghosts::CrowdGroupGlass", function() {
        if (step == 0)
        {
            if (Ghosts::Count() == 0)
                return "no ghosts loaded";
            id1 = Ghosts::PlayerBall(0, true);
            array<float> palette = {1, 0, 0, 0, 0, 1};
            id2 = Ghosts::CrowdCreate(40, palette);
            if (id1 <= 0 || id2 <= 0)
                return "Ghosts::PlayerBall(0, true) " + id1 + ", CrowdCreate " + id2;
            array<int> members;
            array<int> groups;
            for (int i = 0; i < Ghosts::Count(); i++)
            {
                members.insertLast(i);
                groups.insertLast(i % 2);
            }
            Ghosts::CrowdTrailDetail(40, 2);
            array<string> c = {Is(Ghosts::CrowdMembers(id2, members, groups), "Ghosts::CrowdMembers false"),
                               Is(Ghosts::CrowdGroupGlass(id2, 1, 0.3f), "Ghosts::CrowdGroupGlass(group 1, 0.3) false"),
                               Is(!Ghosts::CrowdGroupGlass(id2, 7, 0.3f), "Ghosts::CrowdGroupGlass of a missing group true"),
                               Is(Ghosts::CrowdBallScale(id2, 0.8), "Ghosts::CrowdBallScale false"),
                               Is(Ghosts::CrowdTrailStyle(id2, false, 1, 2.0, 0.05f), "Ghosts::CrowdTrailStyle false"),
                               Is(!Ghosts::CrowdTrailStyle(999999, true, 5), "Ghosts::CrowdTrailStyle of a missing crowd true"),
                               Is(Ghosts::CrowdTrails(id2, 4, 0.25f, 1.0), "Ghosts::CrowdTrails false")};
            s1 = All(c);
            if (s1 != PASS)
                return s1;
            step = 1;
            return WAIT;
        }
        if (Ghosts::CrowdTrailsPending())
            return Elapsed() > 15 ? "Ghosts::CrowdTrailsPending still true after 15 s" : WAIT;
        bool upTo = Ghosts::CrowdTrailsUpTo(id2, 3);
        Ghosts::CrowdTrailDetail(160, 3);
        Draw::Remove(id1);
        Draw::Remove(id2);
        return Is(upTo, "Ghosts::CrowdTrailsUpTo with fading trails false");
    }, 25);
    Add("race", "Draw shapes", "Draw::Tube,Draw::Glow,Draw::Fade,Draw::Ball,Draw::Move,Draw::Show,Draw::Remove,Draw::Clear", function() {
        double x, y, z;
        if (!Race::BallPosition(x, y, z))
            return "no ball position to draw near";
        array<double> path = {x, y, z + 100, x + 200, y, z + 150, x + 400, y + 100, z + 150};
        int glow = Draw::Tube(path, 5, 0.2f, 0.8f, 0.4f, true);
        int glass = Draw::Tube(path, 5, 0.2f, 0.8f, 0.4f, false, 0.3f);
        int ball = Draw::Ball(20, 1, 0.5f, 0.2f, true);
        if (glow <= 0 || glass <= 0 || ball <= 0)
            return "Draw::Tube/Draw::Ball ids " + glow + ", " + glass + ", " + ball;
        array<string> c = {Is(Draw::Glow(glow, 1, 0, 0, 10), "Draw::Glow false"), Is(Draw::Fade(glass, 0.5f), "Draw::Fade false"),
                           Is(Draw::Move(ball, x, y, z + 200), "Draw::Move false"), Is(Draw::Show(ball, false), "Draw::Show false")};
        Draw::Remove(ball);
        c.insertLast(Is(!Draw::Move(ball, x, y, z), "Draw::Remove: Draw::Move after it answered true"));
        Draw::Clear();
        c.insertLast(Is(!Draw::Show(glow, true), "Draw::Clear: Draw::Show after it answered true"));
        return All(c);
    });
    Add("race", "Draw models and effects", "Draw::Model,Draw::Turn,Draw::Scale,Draw::Effect,Draw::Sound,Camera::Shake", function() {
        double x, y, z;
        if (!Race::BallPosition(x, y, z))
            return "no ball position to draw near";
        int model = Draw::Model(Plugins::Folder() + "shapes.txt");
        if (model <= 0)
            return "Draw::Model(shapes.txt) " + model;
        const string wave = "/Game/Packs/Vefects/Easy_Shockwaves_VFX/VFX/Shockwaves/Particles/VFX_Shockwave_01_White_1s.VFX_Shockwave_01_White_1s";
        array<string> c = {Is(Draw::Model(Plugins::Folder() + "missing.txt") == 0, "Draw::Model of a missing file not 0"),
                           Is(Draw::Move(model, x, y, z + 150), "Draw::Move of a model false"), Is(Draw::Turn(model, 10, 45, 0), "Draw::Turn false"),
                           Is(Draw::Scale(model, 0.5), "Draw::Scale false"), Is(Draw::Effect(wave, x, y, z - 47, 0.5), "Draw::Effect false"),
                           Is(!Draw::Effect("/Game/NoSuchEffect.NoSuchEffect", x, y, z), "Draw::Effect of a missing system true"),
                           Is(!Draw::Effect("/Game/Sound/Gameplay/SFX_SoftPop.SFX_SoftPop", x, y, z), "Draw::Effect of a sound true"),
                           Is(!Draw::Sound(wave, 0.3), "Draw::Sound of an effect true"),
                           Is(Draw::Sound("/Game/Sound/Gameplay/SFX_SoftPop.SFX_SoftPop", 0.3), "Draw::Sound false"),
                           // A lite slot (-nosound) has no sound device for a plugin's own .wav: api_tests.py --full checks it.
                           Is(Plugins::ReadFile("nosound.txt") != "" || Draw::Sound(Plugins::Folder() + "beep.wav", 0.3), "Draw::Sound of the plugin's beep.wav false"),
                           Is(!Draw::Sound(Plugins::Folder() + "missing.wav"), "Draw::Sound of a missing .wav true"),
                           Is(Camera::Shake(0.2), "Camera::Shake false")};
        Draw::Remove(model);
        c.insertLast(Is(!Draw::Turn(model, 0, 0, 0), "Draw::Remove: Draw::Turn after it answered true"));
        return All(c);
    });
    Add("race", "Race::NextBounce", "Race::NextBounce", function() {
        double s, x, y, z, nx, ny, nz;
        bool ground;
        if (step == 0)
        {
            while (Race::NextBounce(s, x, y, z, nx, ny, nz, ground)) {}     // the settling bounces before this test
            Console::Run("fling 0 0 1200");       // up, to land again
            step = 1;
            return WAIT;
        }
        while (Race::NextBounce(s, x, y, z, nx, ny, nz, ground))
        {
            double bx, by, bz;
            Race::BallPosition(bx, by, bz);
            if (!ground || nz < 0.5)
                continue;
            array<string> c = {Is(s > 0 && s <= 1, "strength " + s), Is(Math::abs(bz - z - 47.5) < 60, "contact " + z + " below the ball at " + bz)};
            return All(c);
        }
        return Elapsed() > 6 ? "no ground bounce within 6 s of a fling up" : WAIT;
    }, 15);
    Add("race", "PostProcess", "PostProcess::Set,PostProcess::SetWeight,PostProcess::Clear", function() {
        array<string> c = {Is(PostProcess::Set("ColorSaturation", 0, 0, 0, 1), "PostProcess::Set ColorSaturation false"),
                           Is(PostProcess::Set("VignetteIntensity", 0.8), "PostProcess::Set VignetteIntensity false"),
                           Is(!PostProcess::Set("NoSuchSetting", 1), "PostProcess::Set of a missing setting true"),
                           Is(PostProcess::SetWeight(0.5), "PostProcess::SetWeight false")};
        PostProcess::Clear();
        return All(c);
    });
    Add("race", "Camera", "Camera::Project,Camera::Take,Camera::Set,Camera::Release,Camera::IsTaken", function() {
        double x, y, z;
        if (!Race::BallPosition(x, y, z))
            return "no ball position";
        if (step == 0)
        {
            if (!Camera::Take() || !Camera::IsTaken())
                return "Camera::Take/Camera::IsTaken false";
            if (!Camera::Set(x - 800, y, z + 300, -15, 0, 90))
                return "Camera::Set false";
            step = 1;
            return WAIT;
        }
        if (step == 1)
        {
            if (Elapsed() < 1)
                return WAIT;
            float sx, sy;
            if (!Camera::Project(x, y, z, sx, sy))
                return "Camera::Project of the ball in front of the camera false";
            // the camera looks along +X from 800 units behind the ball: a point 5000 units behind the ball is behind it
            if (Camera::Project(x - 5000, y, z + 300, sx, sy))
            {
                Camera::Release();
                return "Camera::Project of a point behind the camera true: " + sx + "," + sy;
            }
            Camera::Release();
            if (Camera::IsTaken())
                return "Camera::IsTaken true after Camera::Release";
            step = 2;
            return WAIT;
        }
        return Elapsed() > 2 ? PASS : WAIT;
    });
    Add("track", "Race::HideBall", "Race::HideBall", function() {
        if (step == 0)
        {
            Race::HideBall(true);
            step = 1;
            return WAIT;
        }
        if (step == 1)
        {
            if (Elapsed() < 1)
                return WAIT;
            Console::Run("ballstate");
            step = 2;
            return WAIT;
        }
        if (step == 2)
        {
            string line = LogLineSince("test: ball ");
            if (line == "")
                return WAIT;
            if (line.findFirst("actor hidden") < 0)
                return "Race::HideBall(true): ballstate " + line;
            Race::HideBall(false);
            mark = Log::LineCount();
            t0 = Host::Time();
            step = 3;
            return WAIT;
        }
        if (step == 3)
        {
            if (Elapsed() < 1)
                return WAIT;
            Console::Run("ballstate");
            step = 4;
            return WAIT;
        }
        string after = LogLineSince("test: ball ");
        if (after == "")
            return WAIT;
        return Is(after.findFirst("actor shown") >= 0, "Race::HideBall(false): ballstate " + after);
    });
}

// --- race: the race running -------------------------------------------------------------------------------------------------
void RegisterRace()
{
    Add("race", "Draw segments and a tube made again", "Draw::Segments,Draw::Retube", function() {
        double x, y, z;
        if (!Race::BallPosition(x, y, z))
            return "no ball position to draw near";
        array<double> pairs = {x, y, z + 300, x + 200, y, z + 300, x, y + 100, z + 300, x, y + 300, z + 300};
        array<double> path = {x, y, z + 400, x + 300, y, z + 400};
        array<double> longer = {x, y, z + 400, x + 300, y, z + 400, x + 300, y + 300, z + 450};
        array<double> one = {x, y, z};
        int segs = Draw::Segments(pairs, 4, 0.9f, 0.9f, 0.2f, true);
        int tube = Draw::Tube(path, 5, 0.2f, 0.8f, 0.4f, true);
        int ball = Draw::Ball(20, 1, 0, 0);
        array<string> c = {Is(segs > 0, "Draw::Segments " + segs), Is(Draw::Segments(one, 4, 1, 1, 1) == 0, "Draw::Segments of one point not 0"),
                           Is(Draw::Retube(tube, longer, 6), "Draw::Retube of a tube false"), Is(Draw::Retube(tube, one, 6), "Draw::Retube to one point (left empty) false"),
                           Is(!Draw::Retube(ball, longer, 6), "Draw::Retube of a ball true"), Is(!Draw::Retube(999999, longer, 6), "Draw::Retube of a missing shape true")};
        Draw::Remove(segs);
        Draw::Remove(tube);
        Draw::Remove(ball);
        return All(c);
    });
    Add("race", "Camera::Sweep", "Camera::Sweep", function() {
        double x, y, z;
        if (!Race::BallPosition(x, y, z))
            return "no ball position";
        double down = -1, up = -1;
        bool a = Camera::Sweep(x, y, z + 2000, x, y, z - 2000, 20, down);      // through the ball (ignored) to the track
        bool b = Camera::Sweep(x, y, z + 20000, x + 100, y, z + 20000, 20, up); // open sky
        array<string> c = {Is(a && down > 0 && down < 1, "Camera::Sweep down through the ball: " + a + " fraction " + down),
                           Is(b && up == 1, "Camera::Sweep in open air: " + b + " fraction " + up)};
        return All(c);
    });
    // The ball on screen and back: the ray under its screen point goes through it, and what's under that point (balls
    // ignored) is the track behind it.
    Add("race", "Camera::Deproject, Pick and PickOn", "Camera::Deproject,Camera::Pick,Camera::PickOn,Camera::Inspecting", function() {
        double x, y, z;
        float sx, sy;
        if (!Race::BallPosition(x, y, z))
            return "no ball position";
        if (!Camera::Project(x, y, z, sx, sy))
            return "Camera::Project of the ball false (it isn't on screen)";
        double ox, oy, oz, dx, dy, dz;
        bool ray = Camera::Deproject(sx, sy, ox, oy, oz, dx, dy, dz);
        double bx = x - ox, by = y - oy, bz = z - oz;
        double toBall = Math::sqrt(bx * bx + by * by + bz * bz);
        double hx, hy, hz, nx, ny, nz;
        int surface = 0;
        bool picked = Camera::Pick(sx, sy, hx, hy, hz, nx, ny, nz, surface);
        double px, py, pz, qx, qy, qz;
        bool on = Camera::PickOn(surface, sx, sy, px, py, pz, qx, qy, qz);
        double ux, uy, uz, vx, vy, vz;
        array<string> c = {Is(ray, "Camera::Deproject false with a player view"),
                           Near(dx * dx + dy * dy + dz * dz, 1, "Camera::Deproject direction length", 0.001),
                           Near((bx * dx + by * dy + bz * dz) / toBall, 1, "Camera::Deproject: the ray under the ball's screen point, towards the ball", 0.001),
                           Is(picked, "Camera::Pick under the ball false"),
                           Is((hx - ox) * dx + (hy - oy) * dy + (hz - oz) * dz > toBall, "Camera::Pick hit something before the ball (balls are ignored)"),
                           Near(nx * nx + ny * ny + nz * nz, 1, "Camera::Pick normal length", 0.001),
                           Is(on, "Camera::PickOn of the picked object false"),
                           Near(Math::sqrt((px - hx) * (px - hx) + (py - hy) * (py - hy) + (pz - hz) * (pz - hz)), 0, "Camera::PickOn: distance from Pick's point", 1),
                           Is(!Camera::PickOn(-1, sx, sy, ux, uy, uz, vx, vy, vz), "Camera::PickOn of a missing object true"),
                           Is(!Camera::Inspecting(), "Camera::Inspecting true in a race")};
        return All(c);
    });
    Add("race", "Race::FreezeBall refused in a run that counts", "Race::FreezeBall", function() {
        if (Race::IsPractice())
            return "SKIP: this run is practice (only a run that counts refuses)";
        if (step == 0)
        {
            Race::FreezeBall(true);
            step = 1;
            return WAIT;
        }
        if (!LogSince("not freezing the ball in a run that counts"))
            return Elapsed() > 3 ? "Race::FreezeBall: no refusal in a run that counts" : WAIT;
        bool frozen = LogSince("froze the player's ball");
        Race::FreezeBall(false);
        return Is(!frozen, "Race::FreezeBall froze the ball in a run that counts");
    }, 8);
    Add("race", "Race::RollCamera turns the view over", "Race::RollCamera", function() {
        // A point above the ball is drawn in the screen's upper part; with the camera rolled by 180 it moves below.
        double x, y, z;
        float sx, sy;
        if (!Race::BallPosition(x, y, z))
            return "no ball position";
        if (step == 0)
        {
            if (!Camera::Project(x, y, z + 300, sx, sy))
                return "Camera::Project of a point above the ball false";
            d1 = sy;
            Race::RollCamera(180);
            step = 1;
            return WAIT;
        }
        if (step == 1)
        {
            if (Elapsed() < 1)
                return WAIT;
            bool seen = Camera::Project(x, y, z + 300, sx, sy);
            d2 = sy;
            Race::RollCamera(0);
            if (!seen)
                return "Camera::Project of a point above the ball false with the camera rolled";
            step = 2;
            return WAIT;
        }
        if (Elapsed() < 2)
            return WAIT;
        Camera::Project(x, y, z + 300, sx, sy);
        array<string> c = {Is(LogSince("hud: rolled the camera"), "no 'rolled the camera' line"),
                           Is(d2 > d1 + 20, "the point above the ball at y " + int(d1) + ", rolled 180 at " + int(d2) + " (want it lower)"),
                           Is(Math::abs(sy - d1) < 20, "back at y " + int(sy) + " after Race::RollCamera(0), want " + int(d1))};
        return All(c);
    }, 8);
    Add("race", "Race::MirrorSteering hooks the ball's moves", "Race::MirrorSteering", function() {
        if (step == 0)
        {
            Race::MirrorSteering(true);
            step = 1;
            return WAIT;
        }
        if (LogSince("steering can't be mirrored"))
        {
            Race::MirrorSteering(false);
            return "Race::MirrorSteering: the ball's Server_ExecuteMove is not as measured";
        }
        if (!LogSince("watching the ball's moves (steering mirror)") && Elapsed() < 3)
            return WAIT;
        bool hooked = LogSince("watching the ball's moves (steering mirror)");
        Race::MirrorSteering(false);
        return Is(hooked, "Race::MirrorSteering: the ball's moves were not hooked");
    }, 8);
    Add("race", "Race running", "Race::IsActive,Race::RunId,Race::GetInput,Race::BallPosition", function() {
        double x, y, jumpX;
        bool jump;
        double bx, by, bz;
        array<string> c = {Is(Race::IsActive(), "Race::IsActive false"), Is(Race::RunId() >= 0, "Race::RunId " + Race::RunId()),
                           Is(Race::GetInput(x, y, jump), "Race::GetInput false"), Is(Race::BallPosition(bx, by, bz), "Race::BallPosition false")};
        return All(c);
    });
    Add("race", "The ball rolls (input reaches it)", "Race::BallPosition", function() {
        double x, y, z;
        if (step == 0)
        {
            Race::BallPosition(x, y, z);
            d1 = x;
            d2 = y;
            d3 = z;
            Console::Run("post 87 1500");
            step = 1;
            return WAIT;
        }
        if (Elapsed() < 2.5)
            return WAIT;
        Race::BallPosition(x, y, z);
        double moved = Math::sqrt((x - d1) * (x - d1) + (y - d2) * (y - d2) + (z - d3) * (z - d3));
        return Is(moved > 100, "Race::BallPosition: the ball moved " + int(moved) + " cm with W held 1.5 s");
    }, 8);
    Add("continuousrespawn", "Race continuous respawn keeps one timed attempt", "Race::ContinuousRespawn,Race::RunId,Race::RunTainted", function() {
        if (Race::TrackKey().findFirst("custom:local:") != 0)
            return Is(!Race::ContinuousRespawn(), "Race::ContinuousRespawn accepted " + Race::TrackKey());
        if (step == 0)
        {
            if (!Race::IsActive() || Race::RunId() < 0)
                return WAIT;
            if (!Race::ContinuousRespawn())
                return "Race::ContinuousRespawn refused the local unpublished map";
            id1 = Race::RunId();
            id2 = Race::Falls();
            d1 = Runs::Elapsed();
            Console::Run("post 87 800");                 // move away from the start before the full restart
            step = 1;
            t0 = Host::Time();
            return WAIT;
        }
        if (step == 1)
        {
            if (Elapsed() < 1.5)
                return WAIT;
            d1 = Runs::Elapsed();
            Console::Run("call BP_MyPlayerController_C ManuallyRestartBall");
            step = 2;
            t0 = Host::Time();
            return WAIT;
        }
        if (step == 2)
        {
            if (Elapsed() < 0.6)
                return WAIT;
            d4 = Runs::Elapsed();
            if (Race::RunId() != id1 || d4 + 0.05 < d1)
                return "full restart changed attempt " + id1 + " to " + Race::RunId() + " or clock " + d1 + " to " + d4;
            d1 = d4;
            if (Race::CheckpointCount() < 1)
                return "the continuous-respawn test map needs a checkpoint";
            mark = Log::LineCount();
            Console::Run("checkpoints");
            step = 3;
            t0 = Host::Time();
            return WAIT;
        }
        if (step == 3)
        {
            string line = LogLineSince("  0 at ");
            int at = line.findFirst("trigger ");
            if (at < 0)
                return Elapsed() > 5 ? "no trigger for checkpoint 0 in the checkpoints command's lines" : WAIT;
            array<string>@ parts = line.substr(at + 8).split(" ");
            if (parts.length() < 3)
                return "can't read the checkpoint trigger in: " + line;
            d2 = parseFloat(parts[0]);
            d3 = parseFloat(parts[1]);
            d4 = parseFloat(parts[2]);
            Console::Run("teleport " + d2 + " " + d3 + " " + d4);
            step = 4;
            t0 = Host::Time();
            return WAIT;
        }
        if (step == 4)
        {
            if (Race::CurrentCheckpoint() < 0)
                return Elapsed() > 5 ? "the checkpoint did not activate" : WAIT;
            id3 = Race::Respawns();
            d1 = Runs::Elapsed();
            Console::Run("post 82 200");                 // R after a checkpoint: return there in the same attempt
            step = 5;
            t0 = Host::Time();
            return WAIT;
        }
        if (step == 5)
        {
            if (Race::Respawns() == id3)
                return Elapsed() > 5 ? "R after the checkpoint did not respawn the ball" : WAIT;
            d4 = Runs::Elapsed();
            if (Race::RunId() != id1 || d4 + 0.05 < d1)
                return "checkpoint R changed attempt " + id1 + " to " + Race::RunId() + " or clock " + d1 + " to " + d4;
            if (Race::CurrentCheckpoint() < 0)
                return "checkpoint R returned to the start";
            string why;
            bool tainted = Race::RunTainted(why);
            bool disabled = Race::ContinuousRespawn(false);
            array<string> checks = {
                Is(tainted && why.findFirst("respawned") >= 0, "continuous respawn did not taint the run: " + why),
                Is(disabled, "Race::ContinuousRespawn(false) refused")};
            return All(checks);
        }
        return WAIT;
    }, 35);
    Add("localstart", "Race starts one local unpublished attempt", "Race::StartLocal,Race::IsActive,Race::RunId", function() {
        if (step == 0)
        {
            if (Race::TrackKey().findFirst("custom:local:") != 0 || Race::IsActive())
                return "the local unpublished map is not waiting on its pre-race screen";
            if (!Race::StartLocal())
                return "Race::StartLocal refused the local unpublished map";
            step = 1;
            t0 = Host::Time();
            return WAIT;
        }
        if (step == 3)
        {
            // Back on the phase's track before the race phase: it presses Play as soon as it finds the track open, and a
            // Play pressed while the track was still loading left the ball ignoring input (measured on 2026-11-25:
            // "The ball rolls" then failed, and every test needing a recorded run with it).
            if (!OnLevel() || Race::IsActive() || Tracks::OpenState() == "opening" || Elapsed() < 4)
                return Elapsed() > 20 ? "the phase's track did not open again after the local-start test" : WAIT;
            pt = Host::Time();
            return s1;
        }
        if (!Race::IsActive() || Race::RunId() < 0)
            return Elapsed() > 8 ? "Race::StartLocal did not start an attempt" : WAIT;
        if (step == 1)
        {
            id1 = Race::RunId();
            d1 = Runs::Elapsed();
            if (!Race::StartLocal())
                return "Race::StartLocal refused the already active attempt";
            step = 2;
            t0 = Host::Time();
            return WAIT;
        }
        if (step == 2)
        {
            if (Elapsed() < 0.5)
                return WAIT;
            bool removed = Tracks::RemoveTemporaryMap(localStartMap);
            localStartMap = "";
            array<string> checks = {
                Is(Race::RunId() == id1, "a repeated Race::StartLocal changed the attempt"),
                Is(Runs::Elapsed() + 0.05 >= d1, "a repeated Race::StartLocal reset the clock"),
                Is(removed, "the local-start test map was not removed")};
            s1 = All(checks);
            level = ChooseLevel();
            OpenLevel();
            step = 3;
            t0 = Host::Time();
            return WAIT;
        }
        return WAIT;
    }, 30);
    // On the workshop test map, never finished: the unranked mark covers a restart and ends when the map is opened again.
    Add("localstart", "Race::StartUnranked", "Race::StartUnranked,Race::IsUnranked", function() {
        if (step == 0)
        {
            if (level.findFirst("workshop:") != 0)
                return "SKIP: the phase was not pointed at the workshop test map";
            if (Race::OnTrack() && !OnLevel() || Tracks::OpenState() == "opening" || Race::Phase() != 0 || Elapsed() < 4)
                return Elapsed() > 25 ? "the test map is not waiting on its pre-race screen: phase " + Race::Phase() : WAIT;
            if (Race::IsUnranked())
                return "Race::IsUnranked true before the start";
            if (!Race::StartUnranked())
                return "Race::StartUnranked refused the workshop map";
            if (!Race::IsUnranked())
                return "Race::IsUnranked false after the start";
            step = 1;
            t0 = Host::Time();
            return WAIT;
        }
        if (step == 1)
        {
            if (!Race::IsActive() || Race::RunId() < 0)
                return Elapsed() > 10 ? "Race::StartUnranked did not start a race: phase " + Race::Phase() : WAIT;
            id1 = Race::RunId();
            if (!Race::StartUnranked())
                return "Race::StartUnranked false in its own running race";
            Console::Run("call BP_MyPlayerController_C ManuallyRestartBall");
            step = 2;
            t0 = Host::Time();
            return WAIT;
        }
        if (step == 2)
        {
            if (!Race::IsActive() || Race::RunId() < 0 || Race::RunId() == id1)
                return Elapsed() > 10 ? "the unranked race did not restart: run " + Race::RunId() + " (was " + id1 + ")" : WAIT;
            mark = Log::LineCount();
            Console::Run("racerun");
            step = 3;
            t0 = Host::Time();
            return WAIT;
        }
        if (step == 3)
        {
            string line = LogLineSince("upload guard ");
            if (line == "")
                return Elapsed() > 5 ? "no racerun report" : WAIT;
            s1 = All(array<string> = {
                Is(line.findFirst("upload guard refuses (an unranked race") >= 0, "the restarted attempt isn't kept off the leaderboard: " + line),
                Is(Race::IsUnranked(), "Race::IsUnranked false after a restart")});
            OpenLevel();
            step = 4;
            t0 = Host::Time();
            return WAIT;
        }
        if (Elapsed() < 4 || !OnLevel() || Race::IsActive() || Tracks::OpenState() == "opening" || Race::Phase() != 0)
            return Elapsed() > 25 ? "the test map did not open again" : WAIT;
        pt = Host::Time();
        return s1 != PASS ? s1 : Is(!Race::IsUnranked(), "Race::IsUnranked true after the map was opened again");
    }, 90);
    Add("race", "Race restart", "Race::Restarts", function() {
        // A restart from the beginning, through the game's own ManuallyRestartBall (what R does before the first
        // checkpoint). Measured 2026-09-30: a Backspace posted to the window never reaches the game's restart (the
        // controller's restart gates all pass; the key is taken before its input action), and this test used to pass
        // only because the ball, still rolling from the test before, fell off the track about 10 s later. A fall isn't a
        // restart (Race::Falls), so that no longer counts.
        if (step == 0)
        {
            id1 = Race::Restarts();
            Console::Run("call BP_MyPlayerController_C ManuallyRestartBall");
            step = 1;
        }
        if (Race::Restarts() == id1 + 1)
            return PASS;
        return Elapsed() > 5 ? "Race::Restarts " + Race::Restarts() + " after a restart, want " + (id1 + 1) : WAIT;
    }, 8);
    Add("race", "Runs: a run is recorded and kept", "Runs::Count,Runs::Id,Runs::TrackKey,Runs::TrackName,Runs::Time,Runs::IsFinished,Runs::Age,Runs::Elapsed,Runs::IsPinned,Runs::SetPinned,Runs::SetKeep", function() {
        // A run is kept when it ends (here: a restart from the beginning) if the ball left the start.
        if (step == 0)
        {
            s1 = Runs::Count() > 0 ? Runs::Id(0) : "";
            d1 = Runs::Elapsed();
            Console::Run("post 87 1200");
            step = 1;
            return WAIT;
        }
        if (step == 1)
        {
            if (Elapsed() < 2.5)
                return WAIT;
            Console::Run("call BP_MyPlayerController_C ManuallyRestartBall");
            step = 2;
            return WAIT;
        }
        if (Runs::Count() == 0 || Runs::Id(0) == s1)
            return Elapsed() > 8 ? "no new run kept after a restart (Runs::Count " + Runs::Count() + ")" : WAIT;
        Runs::SetKeep(10);
        Runs::SetPinned(0, true);
        bool pinned = Runs::IsPinned(0);
        Runs::SetPinned(0, false);
        array<string> c = {Is(d1 >= 0, "Runs::Elapsed " + d1 + " while racing"),
                           Is(Runs::TrackKey(0) == Race::TrackKey(), "Runs::TrackKey " + Runs::TrackKey(0) + ", the race's " + Race::TrackKey()),
                           Is(Runs::TrackName(0) != "", "Runs::TrackName empty"),
                           Is(Runs::Time(0) > 1, "Runs::Time " + Runs::Time(0)),
                           Is(!Runs::IsFinished(0), "Runs::IsFinished true for a restarted run"),
                           Is(Runs::Age(0) >= 0 && Runs::Age(0) < 60, "Runs::Age " + Runs::Age(0)),
                           Is(pinned && !Runs::IsPinned(0), "Runs::SetPinned / IsPinned")};
        return All(c);
    }, 15);
    Add("race", "Runs: a run's ball", "Runs::Ball,Runs::PlaceBall", function() {
        if (Runs::Count() == 0)
            return "no run kept";
        int id = Runs::Ball(0);
        if (id <= 0)
            return "Runs::Ball(0) " + id;
        bool placed = Runs::PlaceBall(id, 0, Runs::Time(0) / 2);
        Draw::Remove(id);
        return Is(placed, "Runs::PlaceBall false");
    });
    Add("race", "Leaderboard extra rows", "Leaderboard::SetExtraRows,Leaderboard::SetExtraRowsIcon,Leaderboard::ExtraRowsShown,Leaderboard::ExtraRowClicked,Leaderboard::ExtraRowPinClicked", function() {
        // The rows' button and clicks through the host's test hooks (rowstab, rowclick, rowpin): what a click does.
        if (step == 0)
        {
            array<string> names = {"api row 1", "api row 2"};
            array<double> times = {12.5, 14.25};
            array<bool> ghosts = {false, true};
            array<bool> pinned = {true, false};
            Leaderboard::SetExtraRows("api tests", names, times, ghosts, pinned);
            Leaderboard::SetExtraRowsIcon("");
            Console::Run("rowstab");
            step = 1;
            return WAIT;
        }
        if (step == 1)
        {
            if (!Leaderboard::ExtraRowsShown())
                return Elapsed() > 5 ? "Leaderboard::ExtraRowsShown false after the rows' button" : WAIT;
            Console::Run("rowclick 1");
            Console::Run("rowpin 0");
            step = 2;
            return WAIT;
        }
        if (step == 2)
        {
            if (Elapsed() < 1)
                return WAIT;
            id1 = Leaderboard::ExtraRowClicked();
            id2 = Leaderboard::ExtraRowPinClicked();
            id3 = Leaderboard::ExtraRowClicked();       // asked again: nothing new
            Console::Run("rowstab");
            step = 3;
            return WAIT;
        }
        if (Leaderboard::ExtraRowsShown() && Elapsed() < 6)
            return WAIT;
        bool closed = !Leaderboard::ExtraRowsShown();
        array<string> none;
        array<double> noTimes;
        array<bool> noGhosts;
        Leaderboard::SetExtraRows("", none, noTimes, noGhosts);
        array<string> c = {Is(id1 == 1, "Leaderboard::ExtraRowClicked " + id1 + ", want 1"),
                           Is(id2 == 0, "Leaderboard::ExtraRowPinClicked " + id2 + ", want 0"),
                           Is(id3 == -1, "Leaderboard::ExtraRowClicked asked again " + id3 + ", want -1"),
                           Is(closed, "the board stayed on the rows after world was picked")};
        return All(c);
    }, 15);
    Add("race", "Race checkpoints, respawns and falls", "Race::CheckpointCount,Race::CheckpointPosition,Race::CurrentCheckpoint,Race::Respawns,Race::Falls", function() {
        // Measured on Leth Trial 01 (9 checkpoint strips): the ball put in checkpoint 0's trigger (the host's
        // "checkpoints" test command logs where it is) makes it current, R respawns there, and a fall 300 m off to
        // the side is counted as a fall and not as an R respawn.
        if (step == 0)
        {
            if (!Race::IsActive())
                return Elapsed() > 15 ? "the race isn't running after the restart" : WAIT;     // R counts only while racing
            int n = Race::CheckpointCount();
            if (n <= 0 && Race::IsCustomTrack())        // the test map may have only a finish: nothing to check here
                return "SKIP: no checkpoints on " + Race::TrackKey() + " (a test map with checkpoints would check these)";
            if (n <= 0)
                return "Race::CheckpointCount " + n + " on " + Race::TrackKey();
            double x, y, z;
            for (int i = 0; i < n; i++)
                if (!Race::CheckpointPosition(i, x, y, z))
                    return "Race::CheckpointPosition(" + i + ") false";
            if (Race::CheckpointPosition(n, x, y, z))
                return "Race::CheckpointPosition(" + n + ") true, past the last one";
            if (Race::CurrentCheckpoint() != -1)
                return "Race::CurrentCheckpoint " + Race::CurrentCheckpoint() + " right after a restart, want -1";
            Console::Run("checkpoints");
            step = 1;
            return WAIT;
        }
        if (step == 1)
        {
            // "  0 at <x> <y> <z>, trigger <x> <y> <z>"
            string line = LogLineSince("  0 at ");
            int at = line.findFirst("trigger ");
            if (at < 0)
                return Elapsed() > 5 ? "no trigger for checkpoint 0 in the checkpoints command's lines" : WAIT;
            array<string>@ parts = line.substr(at + 8).split(" ");
            if (parts.length() < 3)
                return "can't read the trigger in: " + line;
            d1 = parseFloat(parts[0]);
            d2 = parseFloat(parts[1]);
            d3 = parseFloat(parts[2]);
            id1 = Race::Respawns();
            id2 = Race::Falls();
            Console::Run("teleport " + d1 + " " + d2 + " " + d3);
            step = 2;
            t0 = Host::Time();
            return WAIT;
        }
        if (step == 2)
        {
            if (Race::CurrentCheckpoint() != 0)
                return Elapsed() > 4 ? "Race::CurrentCheckpoint " + Race::CurrentCheckpoint() + " with the ball in checkpoint 0's trigger" : WAIT;
            Console::Run("post 82 200");
            step = 3;
            t0 = Host::Time();
            return WAIT;
        }
        if (step == 3)
        {
            if (Race::Respawns() != id1 + 1)
                return Elapsed() > 5 ? "Race::Respawns " + Race::Respawns() + " after R at checkpoint 0, want " + (id1 + 1) : WAIT;
            Console::Run("teleport " + (d1 + 30000) + " " + d2 + " " + d3);
            step = 4;
            t0 = Host::Time();
            return WAIT;
        }
        if (Race::Falls() != id2 + 1)
            return Elapsed() > 10 ? "Race::Falls " + Race::Falls() + " after a fall, want " + (id2 + 1) : WAIT;
        if (Elapsed() < 4)
            return WAIT;                        // the respawn comes a moment after the fall
        array<string> c = {Is(Race::Respawns() == id1 + 1, "Race::Respawns " + Race::Respawns() + " after a fall, want it unchanged at " + (id1 + 1)),
                           Is(Race::CurrentCheckpoint() == 0, "Race::CurrentCheckpoint " + Race::CurrentCheckpoint() + " after the fall's respawn, want 0")};
        return All(c);
    }, 45);
    Add("race", "Race save and load the ball", "Race::SaveBall,Race::LoadBall", function() {
        if (step == 0 && (!Race::IsActive() || Race::RunId() < 0))
            return WAIT;                            // the restarted run begins
        if (step == 0)
        {
            savedBall = Race::SaveBall();
            if (savedBall == "")
                return "Race::SaveBall empty";
            Race::BallPosition(d1, d2, d3);
            Console::Run("post 87 800");
            step = 1;
            return WAIT;
        }
        if (step == 1)
        {
            if (Elapsed() < 1.5)
                return WAIT;
            bool wasPractice = Race::IsPractice();
            if (Race::LoadBall("x", false) || Race::LoadBall("L 1 2 nan\nR 0 0 0", false) || Race::LoadBall("R 0 0 0", false))
                return "Race::LoadBall true for text that isn't a saved state";
            if (Race::IsPractice() != wasPractice)
                return "Race::LoadBall of a bad state changed the run (practice " + Race::IsPractice() + ")";
            if (!Race::LoadBall(savedBall, false))
                return "Race::LoadBall false";
            if (!Race::IsPractice())
                return "Race::IsPractice false after Race::LoadBall (it must make the run practice first)";
            step = 2;
            return WAIT;
        }
        double x, y, z;
        Race::BallPosition(x, y, z);
        double off = Math::sqrt((x - d1) * (x - d1) + (y - d2) * (y - d2) + (z - d3) * (z - d3));
        return Is(off < 30, "Race::LoadBall: the ball is " + int(off) + " cm from where it was saved");
    }, 8);
    Add("race", "Race pause", "Race::SetPaused,Race::IsPaused", function() {
        if (step == 0)
        {
            // Pausing needs a run that doesn't count. Normally "Race save and load the ball" made this run practice;
            // if not, a running run that counts must refuse, and practice (which never finishes) is turned on here.
            if (!Race::IsPractice())
            {
                if (Race::IsActive() && Race::SetPaused(true))
                {
                    Race::SetPaused(false);
                    return "Race::SetPaused(true) paused a run that counts";
                }
                Race::StartPractice();
                if (!Race::IsPractice())
                    return Elapsed() > 4 ? "no practice run to pause (Race::StartPractice didn't take)" : WAIT;
            }
            if (!Race::SetPaused(true))
                return "Race::SetPaused(true) false";
            step = 1;
            return WAIT;
        }
        if (step == 1)
        {
            if (!Race::IsPaused())
                return Elapsed() > 3 ? "Race::IsPaused false after Race::SetPaused(true)" : WAIT;
            Race::SetPaused(false);
            step = 2;
            return WAIT;
        }
        return Race::IsPaused() ? (Elapsed() > 5 ? "Race::IsPaused still true after Race::SetPaused(false)" : WAIT) : PASS;
    }, 8);

    Add("race", "Two to four named replay ghosts", "Replay::PrepareGhosts,Replay::GhostsReady,Replay::StartGhosts,Replay::StopGhosts,Replay::GhostTime,Replay::GhostCount,Replay::GhostName,Replay::GhostDuration,Replay::GhostError", function() {
        if (Runs::Count() == 0)
            return "no recorded run for the multi-ghost replay";
        string replay = Runs::Replay(0);
        if (!Json::Has(replay, "locations"))
            return "the recorded run is not ghost JSON";
        if (step == 0)
        {
            mark = Log::LineCount();
            Console::Run("nghost");
            step = 1;
            t0 = Host::Time();
            return WAIT;
        }
        if (step == 1)
        {
            string session = LogLineSince("session:");
            if (session == "")
                return Elapsed() > 3 ? "the race had no ghost session before the plugin replay" : WAIT;
            if (session.findFirst(Steam::OwnId()) < 0)
                return "the race's ghost session had no own record before the plugin replay: " + session;
            id1 = 2;
            step = 2;
        }
        if (step == 2)
        {
            array<string> names;
            array<string> recordings;
            for (int i = 0; i < id1; i++)
            {
                names.insertLast("api ghost " + (i + 1));
                recordings.insertLast(replay);
            }
            // of four, the first as a recording the host didn't make: the game's "pre patch" stays on that one only
            int marker = replay.findFirst("\"recordedBy\"");
            if (marker < 0)
                return "Runs::Replay doesn't say the host recorded it";
            if (id1 == 4)
                recordings[0] = replay.substr(0, marker) + "\"was" + replay.substr(marker + 1);
            if (!Replay::PrepareGhosts(names, recordings))
                return "Replay::PrepareGhosts(" + id1 + ") failed: " + Replay::GhostError();
            array<string> c = {Is(Replay::GhostCount() == id1, "Replay::GhostCount " + Replay::GhostCount() + ", want " + id1),
                               Is(Replay::GhostName(0) == "api ghost 1", "Replay::GhostName(0) '" + Replay::GhostName(0) + "'"),
                               Is(Replay::GhostDuration(0) > 0, "Replay::GhostDuration(0) " + Replay::GhostDuration(0)),
                               Is(Replay::GhostDuration(id1 - 1) > 0, "Replay::GhostDuration(last) " + Replay::GhostDuration(id1 - 1))};
            string checked = All(c);
            if (checked != PASS)
            {
                Replay::StopGhosts();
                return checked;
            }
            step = 3;
            t0 = Host::Time();
            return WAIT;
        }
        if (step == 3 || step == 8)
        {
            if (!Replay::GhostsReady())
                return Elapsed() > 15 ? "the " + id1 + " replay ghosts did not become ready: " + Replay::GhostError() : WAIT;
            if (step == 3 && id1 == 3)
            {
                // prepared again without a stop in between: the race's own ghost must still come back after it
                array<string> names = {"api ghost 1", "api ghost 2", "api ghost 3"};
                array<string> recordings = {replay, replay, replay};
                if (!Replay::PrepareGhosts(names, recordings))
                    return "a second Replay::PrepareGhosts(3) failed: " + Replay::GhostError();
                step = 8;
                t0 = Host::Time();
                return WAIT;
            }
            if (!Replay::StartGhosts())
                return "Replay::StartGhosts(" + id1 + ") failed: " + Replay::GhostError();
            step = 4;
            t0 = Host::Time();
            return WAIT;
        }
        if (step == 4)
        {
            if (Replay::GhostTime() <= 0.2)
                return Elapsed() > 5 ? "Replay::GhostTime did not advance for " + id1 + " ghosts: " + Replay::GhostTime() : WAIT;
            mark = Log::LineCount();
            Console::Run("nametags");
            step = 5;
            t0 = Host::Time();
            return WAIT;
        }
        if (step == 5)
        {
            string tags = LogLineSince("nametags:");
            if (tags == "")
                return Elapsed() > 3 ? "the name-tag inspection did not answer" : WAIT;
            for (int i = 0; i < id1; i++)
                if (tags.findFirst("api ghost " + (i + 1)) < 0)
                    return "the " + id1 + "-ghost playback has the wrong names: " + tags;
            for (int i = 0; i < id1; i++)
            {
                bool want = id1 == 4 && i == 0;
                if ((tags.findFirst("api ghost " + (i + 1) + " shown, pre patch") >= 0) != want)
                    return "ghost " + (i + 1) + " of " + id1 + (want ? " lost" : " has") + " the game's pre patch label: " + tags;
            }
            id2 = Race::RunId();
            id3 = Race::Restarts();
            d2 = Runs::Elapsed();
            Replay::StopGhosts();
            if (Replay::GhostCount() != 0)
                return "Replay::StopGhosts left " + Replay::GhostCount() + " ghosts";
            mark = Log::LineCount();
            Console::Run("nghost");
            step = 6;
            t0 = Host::Time();
            d1 = 0;
            return WAIT;
        }
        string restored = LogLineSince("session:");
        if (restored == "" || restored.findFirst(Steam::OwnId()) < 0)
        {
            if (Elapsed() > 10)
                return "Replay::StopGhosts did not restore the race's own ghost record: " + restored;
            if (Host::Time() - d1 > 0.5)
            {
                mark = Log::LineCount();
                Console::Run("nghost");
                d1 = Host::Time();
            }
            return WAIT;
        }
        if (Race::RunId() != id2 || Race::Restarts() != id3)
            return "Replay::StopGhosts restarted the race: run " + id2 + " to " + Race::RunId() +
                   ", restarts " + id3 + " to " + Race::Restarts();
        if (d2 >= 0 && Runs::Elapsed() + 0.05 < d2)
            return "Replay::StopGhosts reset the race clock from " + d2 + " to " + Runs::Elapsed();
        if (id1 == 4)
            return PASS;
        id1++;
        step = 2;
        return WAIT;
    }, 75);

    Add("race", "Race practice", "Race::StartPractice,Race::IsPractice", function() {
        if (step == 0)
        {
            // Earlier tests (LoadBall, pause) usually left this run practice already: then this checks that
            // StartPractice keeps it so (practice can't be turned off); otherwise that it turns it on.
            Race::StartPractice();
            step = 1;
            return WAIT;
        }
        return Race::IsPractice() ? PASS : WAIT;
    }, 8);

    // The game's own End_FreeCam does nothing on the pre-race screen: the host gives the ball back itself.
    Add("syncstart", "Race::ForceFreeCam on the pre-race screen", "Race::ForceFreeCam", function() {
        if (step == 0)
        {
            Race::ForceFreeCam(true);
            step = 1;
            t0 = Host::Time();
        }
        if (step == 1)
        {
            if (!Camera::Inspecting())
                return Elapsed() > 3 ? "Race::ForceFreeCam(true) before the race: no free camera" : WAIT;
            Race::ForceFreeCam(false);
            step = 2;
            t0 = Host::Time();
        }
        if (!Camera::Inspecting())
            return Is(Race::Phase() == 0, "Race::ForceFreeCam before the race: phase " + Race::Phase());
        return Elapsed() > 3 ? "Race::ForceFreeCam(false) before the race: still in the free camera" : WAIT;
    });

    Add("syncstart", "Race::Phase and HoldStart", "Race::Phase,Race::IsCountingDown,Race::HoldStart", function() {
        if (step == 0)
        {
            array<string> c = {Is(Race::Phase() == 0, "Race::Phase before Play " + Race::Phase()),
                               Is(!Race::IsCountingDown(), "Race::IsCountingDown before Play true"),
                               Is(Race::HoldStart(true), "Race::HoldStart(true) false")};
            string r = All(c);
            if (r != PASS)
            {
                Race::HoldStart(false);
                return r;
            }
            if (!Race::StartLocal())
            {
                Race::HoldStart(false);
                return "Race::StartLocal false while the start is held";
            }
            step = 1;
            t0 = Host::Time();
            return WAIT;
        }
        int phase = Race::Phase();
        if (phase == 1)
        {
            bool counting = Race::IsCountingDown();
            Race::HoldStart(false);
            return Is(counting, "Race::IsCountingDown false in phase 1");
        }
        if (phase == 2)
        {
            Race::HoldStart(false);
            return PASS;
        }
        return Elapsed() > 5 ? "Race::StartLocal while held: phase " + phase : WAIT;
    });

    Add("syncstart", "Race::Restart", "Race::Restart", function() {
        if (step == 0)
        {
            if (!Race::IsActive() || Race::Phase() != 2)
                return Elapsed() > 8 ? "the race did not run before Race::Restart: phase " + Race::Phase() : WAIT;
            id1 = Race::RunId();
            if (!Race::Restart())
                return "Race::Restart false";
            step = 1;
            t0 = Host::Time();
            return WAIT;
        }
        if (Race::Phase() == 1 || Race::Phase() == 2)
        {
            if (Race::RunId() >= 0 && Race::RunId() != id1)
                return PASS;
        }
        return Elapsed() > 5 ? "Race::Restart: run " + Race::RunId() + " still (was " + id1 + ")" : WAIT;
    });

    Add("syncstart", "Race::ForceFreeCam enters the free camera", "Race::ForceFreeCam", function() {
        if (step == 0)
        {
            if (!Race::ForceFreeCam(true))
                return "Race::ForceFreeCam(true) false";
            step = 1;
            t0 = Host::Time();
            return WAIT;
        }
        if (step == 1)
        {
            if (!Camera::Inspecting())
                return Elapsed() > 3 ? "Race::ForceFreeCam(true): Camera::Inspecting still false" : WAIT;
            if (!Race::ForceFreeCam(false))
                return "Race::ForceFreeCam(false) false";
            step = 2;
            t0 = Host::Time();
            return WAIT;
        }
        if (step == 2)
        {
            if (Camera::Inspecting())
                return Elapsed() > 3 ? "Race::ForceFreeCam(false): still in the free camera" : WAIT;
            bool removed = Tracks::RemoveTemporaryMap(syncStartMap);
            syncStartMap = "";
            level = ChooseLevel();
            OpenLevel();
            if (!removed)
                return "the sync start test map was not removed";
            step = 3;
            t0 = Host::Time();
            return WAIT;
        }
        if (!OnLevel() || Race::IsActive() || Tracks::OpenState() == "opening" || Elapsed() < 4)
            return Elapsed() > 20 ? "the phase's track did not open again after the sync start tests" : WAIT;
        pt = Host::Time();
        return PASS;
    }, 30);
}

// --- workshop: a custom track -------------------------------------------------------------------------------------------------
void RegisterWorkshop()
{
    Add("workshop", "Tracks::OpenWorkshop opened a workshop track", "Tracks::OpenWorkshop,Tracks::OpenState,Race::IsCustomTrack,Race::TrackKey", function() {
        array<string> c = {Is(Race::IsCustomTrack(), "Race::IsCustomTrack false"), Is(Race::TrackKey().findFirst("custom:") == 0, "Race::TrackKey '" + Race::TrackKey() + "'"),
                           Is(Tracks::OpenState() == "open" || Tracks::OpenState() == "idle", "Tracks::OpenState '" + Tracks::OpenState() + "'")};
        return All(c);
    });
    Add("workshop", "Race::TrackImage of a workshop track", "Race::TrackImage", function() {
        // A workshop track's folder has "<track>_<author>.jpg" beside the map (measured).
        string image = Race::TrackImage();
        return Is(image.length() > 4 && image.substr(image.length() - 4) == ".jpg", "Race::TrackImage '" + image + "', want the .jpg beside the map");
    });
    Add("workshop", "Ghosts of the track on screen", "Ghosts::Load", function() {
        if (step == 0)
        {
            if (!Ghosts::Load("", 3))
                return Elapsed() > 30 ? "Ghosts::Load(\"\") answered false for 30 s" : WAIT;
            step = 1;
            return WAIT;
        }
        string state = Ghosts::State();
        if (state.findFirst("error") == 0)
            return "State " + state;
        return state == "ready" ? PASS : WAIT;
    }, 60);
}

// --- editor ---------------------------------------------------------------------------------------------------------------------
int piece = -1;
array<int> uAllPieces;          // every piece of the editor's map when the editor phase began
array<int> uGroupPieces;         // the pieces the undo step and group tests placed

// The pieces a test placed (uGroupPieces) taken away, then the failure (if any) passed on: a failing test leaves nothing
// on the map.
string Cleanup(const string &in failure)
{
    array<string> noClasses;
    array<double> noTransforms;
    if (uGroupPieces.length() > 0)
        Editor::ReplacePieces(uGroupPieces, noClasses, noTransforms);
    uGroupPieces.resize(0);
    return failure;
}
int choice = -1;

void RegisterEditor()
{
    Add("editor", "Race::StartLocal refuses the editor", "Race::StartLocal", function() {
        return Is(!Race::StartLocal(), "Race::StartLocal accepted an editor map");
    });
    Add("editor", "Editor open with pieces", "Editor::IsOpen,Editor::Pieces,Editor::PieceClass,Editor::MapName,Editor::IsTesting,Editor::Typing,Editor::Placed", function() {
        array<int>@ pieces = Editor::Pieces();
        piece = -1;
        for (uint i = 0; i < pieces.length() && piece < 0; i++)
            if (Editor::PieceClass(pieces[i]).findFirst("Track") >= 0 || Editor::PieceClass(pieces[i]).findFirst("Ramp") >= 0)
                piece = pieces[i];
        if (piece < 0 && pieces.length() > 0)
            piece = pieces[0];
        array<string> c = {Is(Editor::IsOpen(), "Editor::IsOpen false"), Is(pieces.length() > 0, "Editor::Pieces empty"), Is(Editor::PieceClass(piece).findFirst("_C") > 0, "Editor::PieceClass '" + Editor::PieceClass(piece) + "'"),
                           Is(Editor::MapName() != "", "Editor::MapName empty for a saved map"), Is(!Editor::IsTesting(), "Editor::IsTesting true while editing"),
                           Is(!Editor::Typing(), "Editor::Typing true with no text box focused"), Is(Editor::Placed().length() == 0, "Editor::Placed not empty with nothing placed")};
        uAllPieces = pieces;
        return All(c);
    });
    // Since Ballest 0.4.3 most pieces are dormant (no actor until edited): every id from Editor::Pieces must still work
    // on later frames, not just in the frame it was listed.
    Add("editor", "Editor piece ids stay valid", "Editor::Pieces,Editor::GetLocation,Editor::PieceClass", function() {
        if (step == 0)
        {
            t0 = Host::Time();
            step = 1;
            return WAIT;
        }
        if (Elapsed() < 1)
            return WAIT;
        int bad = 0;
        string first = "";
        double x, y, z;
        for (uint i = 0; i < uAllPieces.length(); i++)
            if (!Editor::GetLocation(uAllPieces[i], x, y, z) || Editor::PieceClass(uAllPieces[i]).findFirst("_C") < 0)
            {
                bad++;
                if (first == "")
                    first = "" + uAllPieces[i];
            }
        array<int>@ now = Editor::Pieces();
        int missing = 0;
        for (uint i = 0; i < uAllPieces.length(); i++)
            if (now.find(uAllPieces[i]) < 0)
                missing++;
        array<string> c = {Is(bad == 0, bad + " of " + uAllPieces.length() + " piece ids no longer work a second later (first " + first + ")"),
                           Is(missing == 0 && now.length() == uAllPieces.length(), "Editor::Pieces a second later: " + now.length() + " pieces, " + missing + " of the first list missing")};
        return All(c);
    });
    Add("editor", "Editor compatible native palette materials", "Editor::CanRecolorMaterial,Editor::RecolorPiece", function() {
        string original = "/Game/Art/Materials/Environment/Materials/M_BaseSurface_Metal.M_BaseSurface_Metal";
        string red = "/Game/Art/Materials/Environment/Materials/Instances_2/MI_Env_Red_Smooth.MI_Env_Red_Smooth";
        string blue = "/Game/Art/Materials/Environment/Materials/Instances_2/MI_Env_Blue_Smooth.MI_Env_Blue_Smooth";
        if (!Editor::CanRecolorMaterial(original, red) || Editor::CanRecolorMaterial(original, "/Game/NoSuch"))
            return "Unexpected material compatibility";
        double x, y, z;
        if (!Editor::GetLocation(piece, x, y, z)) return "Missing fixture piece";
        array<string> classes = {"/Game/LevelEditor/PackageAssets/MultiplayerLevelEditor/ExampleObjects/BallestPieces/BP_Track_Short1.BP_Track_Short1_C"};
        array<double> transform = {x, y, z + 6000, 0, 0, 0, 1, 1, 1};
        array<int>@ added = Editor::SpawnPieces(classes, transform);
        if (added.length() != 1) return "Could not paste the test piece";
        int id = added[0];
        bool unknown = Editor::RecolorPiece(-1, original, red);
        bool first = Editor::RecolorPiece(id, original, red);
        bool missing = Editor::RecolorPiece(id, original, blue);
        bool second = Editor::RecolorPiece(id, red, blue);
        bool shows = false;
        for (int slot = 0; slot < 8 && !shows; slot++)
            shows = Editor::GetMaterial(id, slot) == "MI_Env_Blue_Smooth";
        array<string> noClasses;
        array<double> noTransforms;
        Editor::ReplacePieces(added, noClasses, noTransforms);
        array<string> c = {Is(!unknown && first && !missing && second, "Expected only matching slots on an existing piece to change"),
                           Is(shows, "Editor::RecolorPiece: no slot of the piece shows MI_Env_Blue_Smooth after recolouring it blue")};
        return All(c);
    });
    Add("editor", "Editor move and turn a piece", "Editor::GetLocation,Editor::SetLocation,Editor::GetRotation,Editor::SetRotation", function() {
        double x, y, z, p, w, r;
        if (!Editor::GetLocation(piece, x, y, z) || !Editor::GetRotation(piece, p, w, r))
            return "Editor::GetLocation/Editor::GetRotation false";
        if (!Editor::SetLocation(piece, x + 10, y, z) || !Editor::SetRotation(piece, p, w + 15, r))
            return "Editor::SetLocation/Editor::SetRotation false";
        double x2, y2, z2, p2, w2, r2;
        Editor::GetLocation(piece, x2, y2, z2);
        Editor::GetRotation(piece, p2, w2, r2);
        Editor::SetLocation(piece, x, y, z);
        Editor::SetRotation(piece, p, w, r);
        array<string> c = {Near(x2, x + 10, "Editor::SetLocation: x after it", 0.01), Near(Math::abs(Math::sin((w2 - w - 15) * 3.14159265 / 180)), 0, "Editor::SetRotation: yaw after it", 0.001),
                           Is(!Editor::SetLocation(-5, 0, 0, 0), "Editor::SetLocation of a missing piece true")};
        return All(c);
    });
    Add("editor", "Editor selection", "Editor::Select,Editor::Selection,Editor::SetOutline,Editor::ScreenPosition,Editor::ViewForward", function() {
        array<int> one = {piece};
        Editor::Select(one);
        array<int>@ sel = Editor::Selection();
        double fx, fy, fz;
        Editor::ViewForward(fx, fy, fz);
        float sx, sy;
        Editor::ScreenPosition(piece, sx, sy);
        array<int> none;
        bool outline = Editor::SetOutline(piece, true) && Editor::SetOutline(piece, false);
        Editor::Select(none);
        array<string> c = {Is(sel.length() == 1 && sel[0] == piece, "Editor::Selection after Editor::Select: " + sel.length()), Is(Editor::Selection().length() == 0, "Editor::Selection not empty after Editor::Select([])"),
                           Near(fx * fx + fy * fy + fz * fz, 1, "Editor::ViewForward length", 0.001), Is(outline, "Editor::SetOutline false")};
        return All(c);
    });
    Add("editor", "Editor duplicate and rotate", "Editor::DuplicateSelection,Editor::RotatePieces", function() {
        array<int> one = {piece};
        Editor::Select(one);
        array<int>@ copies = Editor::DuplicateSelection();
        if (copies.length() != 1)
            return "Editor::DuplicateSelection made " + copies.length();
        array<int>@ selected = Editor::Selection();
        bool copySelected = selected.length() == 1 && selected[0] == copies[0];
        double x, y, z, p, w, r;
        Editor::GetLocation(copies[0], x, y, z);
        Editor::GetRotation(copies[0], p, w, r);
        // about a point 100 units along +X from the piece: a yaw of +90 takes the piece from 100 units on -X of it to
        // 100 units on -Y of it (FQuat about +Z, as FRotator yaw)
        Editor::RotatePieces(copies, x + 100, y, z, 0, 0, 90);
        double p2, w2, r2, x2, y2, z2;
        Editor::GetRotation(copies[0], p2, w2, r2);
        Editor::GetLocation(copies[0], x2, y2, z2);
        Editor::SetLocation(copies[0], x, y, z + 5000);            // out of the way (the map is never saved)
        array<int> none;
        Editor::Select(none);
        bool movedWithNothing = Editor::MoveSelection(100, 0, 0);
        array<string> c = {Is(copySelected, "Editor::DuplicateSelection: the copy isn't the selection (" + selected.length() + " selected)"),
                           Near(Math::cos((w2 - w - 90) * 3.14159265 / 180), 1, "Editor::RotatePieces: yaw after 90 about z", 0.0001),
                           Near(x2, x + 100, "Editor::RotatePieces about an offset point: x", 0.5),
                           Near(y2, y - 100, "Editor::RotatePieces about an offset point: y", 0.5),
                           Near(z2, z, "Editor::RotatePieces about an offset point: z", 0.5),
                           Is(!movedWithNothing, "Editor::MoveSelection true with nothing selected")};
        return All(c);
    });
    // A duplicate is one step of the editor's undo history: undo takes the copy away again.
    Add("editor", "Editor duplicate is one undo step", "Editor::DuplicateSelection,Editor::Undo", function() {
        if (step == 0)
        {
            array<int> one = {piece};
            Editor::Select(one);
            id2 = Editor::Pieces().length();
            array<int>@ copies = Editor::DuplicateSelection();
            if (copies.length() != 1)
                return "Editor::DuplicateSelection made " + copies.length();
            id1 = copies[0];
            if (int(Editor::Pieces().length()) != id2 + 1)
                return "Editor::Pieces after Editor::DuplicateSelection: " + Editor::Pieces().length() + ", want " + (id2 + 1);
            if (!Editor::Undo())
                return "Editor::Undo false in the editor";
            t0 = Host::Time();
            step = 1;
            return WAIT;
        }
        if (Elapsed() < 1)
            return WAIT;
        array<int> none;
        Editor::Select(none);
        array<string> c = {Is(int(Editor::Pieces().length()) == id2 && Editor::Pieces().find(id1) < 0,
                              "Editor::Undo after Editor::DuplicateSelection: " + Editor::Pieces().length() + " pieces, want " + id2),
                           Is(Editor::Pieces().find(piece) >= 0, "Editor::Undo after Editor::DuplicateSelection took the original")};
        return All(c);
    }, 10);
    // Outside a session, Leave keeps a solo editor (and its unsaved work) open.
    Add("editor", "Together leave in a solo editor", "Together::Leave", function() {
        if (step == 0)
        {
            Together::Leave();
            t0 = Host::Time();
            step = 1;
            return WAIT;
        }
        if (Elapsed() < 2)
            return WAIT;
        return Is(Editor::IsOpen() && !Together::IsHosting() && !Together::IsJoined(),
                  "Together::Leave outside a session left the editor");
    }, 10);
    Add("editor", "Editor piece scale", "Editor::GetScale", function() {
        double sx = 0, sy = 0, sz = 0, mx, my, mz;
        bool ok = Editor::GetScale(piece, sx, sy, sz);
        array<string> c = {Is(ok && sx > 0 && sy > 0 && sz > 0, "Editor::GetScale: " + ok + " " + sx + " " + sy + " " + sz),
                           Is(!Editor::GetScale(-5, mx, my, mz), "Editor::GetScale of a missing piece true")};
        return All(c);
    });
    // A piece pasted out of the way (the map is never saved), then the editor's undo takes it away and redo brings it back:
    // each one step of HistoryMoves.
    Add("editor", "Editor spawn, undo and redo", "Editor::SpawnPieces,Editor::Undo,Editor::Redo,Editor::HistoryMoves", function() {
        if (step == 0)
        {
            double x, y, z;
            Editor::GetLocation(piece, x, y, z);
            array<string> classes = {Editor::PieceClass(piece)};
            array<double> transforms = {x, y, z + 6000, 0, 0, 0, 2, 1, 1};
            array<int>@ made = Editor::SpawnPieces(classes, transforms);
            if (made.length() != 1)
                return "Editor::SpawnPieces made " + made.length();
            id1 = made[0];
            id2 = Editor::Pieces().length();
            double sx, sy, sz;
            if (!Editor::GetScale(id1, sx, sy, sz) || Abs(sx - 2) > 0.001)
                return "Editor::SpawnPieces: scale x of the new piece " + sx + ", want 2";
            array<string> bad = {"/Game/NoSuch/BP_NoSuch.BP_NoSuch_C"};
            array<double> one = {x, y, z + 6000, 0, 0, 0, 1, 1, 1};
            if (Editor::SpawnPieces(bad, one).length() != 0)
                return "Editor::SpawnPieces of a missing class made pieces";
            id3 = Editor::HistoryMoves();
            if (!Editor::Undo())
                return "Editor::Undo false in the editor";
            if (int(Editor::Pieces().length()) != id2 - 1)       // the list is current in the same call
                return "Editor::Pieces right after Editor::Undo: " + Editor::Pieces().length() + " pieces, want " + (id2 - 1);
            t0 = Host::Time();
            step = 1;
            return WAIT;
        }
        if (step == 1)
        {
            if (Elapsed() < 1)
                return WAIT;
            if (Editor::HistoryMoves() != id3 + 1)
                return "Editor::HistoryMoves " + Editor::HistoryMoves() + " after Editor::Undo, want " + (id3 + 1);
            if (int(Editor::Pieces().length()) != id2 - 1 || Editor::Pieces().find(id1) >= 0)
                return "Editor::Undo: the pasted piece is still there (" + Editor::Pieces().length() + " pieces, were " + id2 + ")";
            if (!Editor::Redo())
                return "Editor::Redo false in the editor";
            t0 = Host::Time();
            step = 2;
            return WAIT;
        }
        if (Elapsed() < 1)
            return WAIT;
        array<int> none;
        Editor::Select(none);
        // the redone piece: back where it was pasted, at scale x 2
        double x, y, z, px, py, pz, sx = 0, sy, sz;
        Editor::GetLocation(piece, x, y, z);
        array<int>@ all = Editor::Pieces();
        int back = -1;
        for (uint i = 0; i < all.length() && back < 0; i++)
            if (Editor::PieceClass(all[i]) == Editor::PieceClass(piece) && Editor::GetLocation(all[i], px, py, pz) &&
                Abs(px - x) < 0.5 && Abs(py - y) < 0.5 && Abs(pz - z - 6000) < 0.5)
                back = all[i];
        Editor::GetScale(back, sx, sy, sz);
        array<string> c = {Near(Editor::HistoryMoves(), id3 + 2, "Editor::HistoryMoves after Editor::Redo"),
                           Is(int(Editor::Pieces().length()) == id2, "Editor::Redo: " + Editor::Pieces().length() + " pieces, want " + id2),
                           Is(back >= 0, "Editor::Redo: the pasted piece isn't back where it was"),
                           Near(sx, 2, "Editor::Redo: the pasted piece's scale x", 0.001)};
        return All(c);
    });
    // What a plugin reported on Ballest 0.4.3: undo said yes but the pieces and their transforms didn't match. Moves,
    // a turn and a delete, each undone and redone, checked by exact transforms and by the piece list.
    Add("editor", "Editor undo and redo restore moves and deletes", "Editor::SetLocation,Editor::SetRotation,Editor::Undo,Editor::Redo,Editor::ReplacePieces,Editor::Pieces,Editor::BeginUndoStep,Editor::EndUndoStep", function() {
        const string cube = "/Game/LevelEditor/PackageAssets/MultiplayerLevelEditor/ExampleObjects/BallestPieces/BP_Prim_Cube.BP_Prim_Cube_C";
        double x, y, z, pitch, yaw, roll;
        if (step > 0 && Elapsed() < 1)
            return WAIT;
        if (step == 0)
        {
            Editor::GetLocation(piece, x, y, z);
            array<string> classes = {cube};
            array<double> transforms = {x + 3000, y, z + 9000, 0, 0, 0, 1, 1, 1};
            Editor::BeginUndoStep("api place");
            array<int>@ made = Editor::PlacePieces(classes, transforms);
            Editor::EndUndoStep();
            if (made.length() != 1 || made[0] < 0)
                return "Editor::PlacePieces placed nothing";
            id1 = made[0];
            uGroupPieces = made;
            Editor::GetLocation(id1, d1, d2, d3);
            id2 = Editor::Pieces().length();
            step = 1;
        }
        else if (step == 1)
        {
            if (Editor::Pieces().find(id1) < 0)
                return Cleanup("Editor::Pieces doesn't list the placed piece");
            Editor::BeginUndoStep("api move");
            bool moved = Editor::SetLocation(id1, d1 + 300, d2 + 200, d3 + 100) && Editor::SetRotation(id1, 0, 30, 0);
            Editor::EndUndoStep();
            if (!moved)
                return Cleanup("Editor::SetLocation / SetRotation false");
            Editor::GetLocation(id1, x, y, z);
            Editor::GetRotation(id1, pitch, yaw, roll);
            if (Abs(x - d1 - 300) > 0.01 || Abs(z - d3 - 100) > 0.01 || Abs(yaw - 30) > 0.01)
                return Cleanup("Editor::SetLocation/SetRotation: at " + x + "," + y + "," + z + " yaw " + yaw);
            id3 = Editor::HistoryMoves();
            if (!Editor::Undo())
                return Cleanup("Editor::Undo false");
            Editor::GetLocation(id1, x, y, z);          // current in the same call
            if (Abs(x - d1) > 0.01 || Abs(z - d3) > 0.01)
                return Cleanup("Editor::GetLocation right after Editor::Undo of a move: " + x + "," + y + "," + z + ", want " + d1 + "," + d2 + "," + d3);
            step = 2;
        }
        else if (step == 2)
        {
            if (!Editor::GetLocation(id1, x, y, z) || !Editor::GetRotation(id1, pitch, yaw, roll))
                return Cleanup("Editor::Undo of a move: the piece's id no longer works");
            array<string> c = {Near(x, d1, "Editor::Undo of a move: x", 0.01), Near(y, d2, "Editor::Undo of a move: y", 0.01),
                               Near(z, d3, "Editor::Undo of a move: z", 0.01), Near(yaw, 0, "Editor::Undo of a turn: yaw", 0.01),
                               Is(int(Editor::Pieces().length()) == id2 && Editor::Pieces().find(id1) >= 0, "Editor::Undo of a move: " + Editor::Pieces().length() + " pieces, want " + id2),
                               Is(Editor::HistoryMoves() == id3 + 1, "Editor::HistoryMoves after Undo")};
            string r = All(c);
            if (r != PASS)
                return Cleanup(r);
            if (!Editor::Redo())
                return Cleanup("Editor::Redo false");
            step = 3;
        }
        else if (step == 3)
        {
            Editor::GetLocation(id1, x, y, z);
            Editor::GetRotation(id1, pitch, yaw, roll);
            array<string> c = {Near(x, d1 + 300, "Editor::Redo of a move: x", 0.01), Near(y, d2 + 200, "Editor::Redo of a move: y", 0.01),
                               Near(z, d3 + 100, "Editor::Redo of a move: z", 0.01), Near(yaw, 30, "Editor::Redo of a turn: yaw", 0.01)};
            string r = All(c);
            if (r != PASS)
                return Cleanup(r);
            // the move is in the game's own record of the piece, not only on its actor: a prefab of it and another
            // piece (saved from the editor's records) has them as far apart as their actors are
            double ox, oy, oz;
            Editor::GetLocation(piece, ox, oy, oz);
            array<int> both = {id1, piece};
            Editor::Select(both);
            string reply, removed;
            Prefabs::Save("api_tests_move", true, reply);
            string text = Prefabs::Read("api_tests_move");
            Prefabs::Delete("api_tests_move", removed);
            array<int> none;
            Editor::Select(none);
            double ex = Json::Number(text, "items.0.transform.location.0", 0) - Json::Number(text, "items.1.transform.location.0", 0);
            double ey = Json::Number(text, "items.0.transform.location.1", 0) - Json::Number(text, "items.1.transform.location.1", 0);
            double ez = Json::Number(text, "items.0.transform.location.2", 0) - Json::Number(text, "items.1.transform.location.2", 0);
            double recorded = Math::sqrt(ex * ex + ey * ey + ez * ez);
            double actual = Math::sqrt((x - ox) * (x - ox) + (y - oy) * (y - oy) + (z - oz) * (z - oz));
            if (Json::Count(text, "items") != 2 || Abs(recorded - actual) > 0.5)
                return Cleanup("Editor::SetLocation: the editor's record has the pieces " + recorded + " apart, their actors " + actual + " (" + reply + ")");
            array<int> gone = {id1};
            array<string> noClasses;
            array<double> noTransforms;
            Editor::BeginUndoStep("api delete");
            Editor::ReplacePieces(gone, noClasses, noTransforms);
            Editor::EndUndoStep();
            uGroupPieces.resize(0);
            step = 4;
        }
        else if (step == 4)
        {
            if (int(Editor::Pieces().length()) != id2 - 1 || Editor::Pieces().find(id1) >= 0)
                return "Editor::ReplacePieces (delete): " + Editor::Pieces().length() + " pieces, want " + (id2 - 1);
            if (!Editor::Undo())
                return "Editor::Undo false after a delete";
            step = 5;
        }
        else
        {
            // the deleted piece is back where it was moved to, turned as it was
            array<int>@ all = Editor::Pieces();
            int back = -1;
            for (uint i = 0; i < all.length() && back < 0; i++)
                if (Editor::PieceClass(all[i]) == "BP_Prim_Cube_C" && Editor::GetLocation(all[i], x, y, z) &&
                    Abs(x - d1 - 300) < 0.01 && Abs(y - d2 - 200) < 0.01 && Abs(z - d3 - 100) < 0.01)
                    back = all[i];
            if (back >= 0)
                uGroupPieces = {back};
            Editor::GetRotation(back, pitch, yaw, roll);
            array<string> c = {Is(int(all.length()) == id2, "Editor::Undo of a delete: " + all.length() + " pieces, want " + id2),
                               Is(back >= 0, "Editor::Undo of a delete: the piece isn't back where it was"),
                               Near(yaw, 30, "Editor::Undo of a delete: yaw", 0.01)};
            return Cleanup(All(c));
        }
        t0 = Host::Time();
        return WAIT;
    }, 20);
    // Since Ballest 0.4.3 a piece that is deselected goes dormant (its actor destroyed, another made when it's next
    // needed): its id must still be the same piece, and Editor::Pieces must still list it under that id.
    Add("editor", "Editor piece ids survive selection changes", "Editor::Select,Editor::Selection,Editor::GetLocation,Editor::Pieces", function() {
        const string cube = "/Game/LevelEditor/PackageAssets/MultiplayerLevelEditor/ExampleObjects/BallestPieces/BP_Prim_Cube.BP_Prim_Cube_C";
        double x, y, z;
        if (step > 0 && Elapsed() < 1)
            return WAIT;
        if (step == 0)
        {
            Editor::GetLocation(piece, x, y, z);
            array<string> classes = {cube, cube};
            array<double> transforms = {x + 6000, y, z + 9000, 0, 0, 0, 1, 1, 1, x + 7500, y, z + 9000, 0, 0, 0, 1, 1, 1};
            array<int>@ made = Editor::PlacePieces(classes, transforms);
            uGroupPieces = made;
            if (made.length() != 2 || made[0] < 0 || made[1] < 0)
                return Cleanup("Editor::PlacePieces placed " + made.length());
            id1 = made[0];
            id2 = made[1];
            Editor::Select(made);
            step = 1;
        }
        else if (step == 1)
        {
            array<int> one = {id1};
            Editor::Select(one);            // the other deselected
            step = 2;
        }
        else if (step == 2)
        {
            array<int> none;
            Editor::Select(none);           // both deselected
            step = 3;
        }
        else
        {
            Editor::GetLocation(piece, x, y, z);
            double ax = 0, ay = 0, az = 0, bx = 0, by = 0, bz = 0;
            bool a = Editor::GetLocation(id1, ax, ay, az);
            bool b = Editor::GetLocation(id2, bx, by, bz);
            array<int>@ all = Editor::Pieces();
            array<int> both = {id1, id2};
            Editor::Select(both);
            array<int>@ sel = Editor::Selection();
            array<int> none;
            Editor::Select(none);
            array<string> c = {Is(a && b, "Editor::GetLocation of deselected pieces: " + a + "/" + b),
                               Near(ax, x + 6000, "the first piece's x after it was deselected", 0.5), Near(bx, x + 7500, "the second piece's x after it was deselected", 0.5),
                               Is(all.find(id1) >= 0 && all.find(id2) >= 0, "Editor::Pieces lacks the deselected pieces' ids"),
                               Is(sel.length() == 2 && sel.find(id1) >= 0 && sel.find(id2) >= 0, "Editor::Selection after selecting them again: " + sel.length() + " pieces, ids match " + (sel.find(id1) >= 0) + "/" + (sel.find(id2) >= 0))};
            return Cleanup(All(c));
        }
        t0 = Host::Time();
        return WAIT;
    }, 15);
    Add("editor", "Editor material library", "Editor::PaletteMaterials,Editor::GreyTexture", function() {
        array<string>@ lines = Editor::PaletteMaterials();
        if (lines.length() == 0)
            return "Editor::PaletteMaterials empty in the editor";
        string surface = "";
        bool shaped = true;
        for (uint i = 0; i < lines.length(); i++)
        {
            array<string>@ f = lines[i].split("|");
            shaped = shaped && f.length() == 8 && f[1].findFirst("/Game/") == 0;
            if (surface == "" && f.length() >= 7 && f[6] != "")
                surface = f[6].findFirst("bump:") == 0 ? f[6].substr(5) : f[6];
        }
        if (surface == "")
            return "Editor::PaletteMaterials: no material names a texture";
        string grey = Editor::GreyTexture(surface);
        array<string> c = {Is(shaped, "Editor::PaletteMaterials: a line isn't category|path|r|g|b|preview|surface|bumps with a /Game/ path"),
                           Is(grey.findFirst(".bmp") > 0, "Editor::GreyTexture made no picture of " + surface),
                           Is(Editor::GreyTexture("/Game/NoSuch/T_NoSuch.T_NoSuch") == "", "Editor::GreyTexture of a missing texture not empty")};
        return All(c);
    });
    Add("editor", "Editor item names, mesh curves and named points", "Editor::ItemName,Editor::CurveData,Editor::CurvePoints,Editor::Sockets", function() {
        const string cube = "/Game/LevelEditor/PackageAssets/MultiplayerLevelEditor/ExampleObjects/BallestPieces/BP_Prim_Cube.BP_Prim_Cube_C";
        const string curve = "/Game/LevelEditor/PackageAssets/MultiplayerLevelEditor/Splines/BP_Spline.BP_Spline_C";
        const string tube = "/Game/LevelEditor/PackageAssets/BallestAssets/MapPieces/GlossyRed/BP_GlossyRed_Tube_Bend_45.BP_GlossyRed_Tube_Bend_45_C";
        double x, y, z;
        Editor::GetLocation(piece, x, y, z);
        array<string> classes = {cube, curve, tube};
        array<double> transforms = {x, y, z + 11000, 0, 0, 0, 1, 1, 1,
                                    x + 2000, y + 300, z + 11000, 20, 90, 0, 1, 1, 1,     // moved and turned: the points are in the world
                                    x + 4000, y, z + 11000, 0, 0, 0, 1, 1, 1};
        array<int>@ made = Editor::PlacePieces(classes, transforms);
        array<int> placed;
        for (uint i = 0; i < made.length(); i++)
            if (made[i] >= 0)
                placed.insertLast(made[i]);
        uGroupPieces = placed;              // taken away whatever happens
        if (made.length() != 3 || made[0] < 0 || made[1] < 0 || made[2] < 0)
            return Cleanup("Editor::PlacePieces placed " + placed.length() + " of a cube, a mesh curve and a tube");
        string cubeData = Editor::CurveData(made[0]), cubePoints = Editor::CurvePoints(made[0]);
        string data = Editor::CurveData(made[1]), points = Editor::CurvePoints(made[1]);
        string tubeSockets = Editor::Sockets(made[2]), cubeSockets = Editor::Sockets(made[0]);
        string name = Editor::ItemName(made[0]);
        array<string> c = {Is(cubeData == "" && cubePoints == "", "Editor::CurveData / CurvePoints of a cube not empty: '" + cubeData + "' '" + cubePoints + "'"),
                           Is(data.findFirst("points") >= 0, "Editor::CurveData of a mesh curve: '" + data + "'"),
                           Is(points.findFirst("\"points\":[{") >= 0 && points.findFirst("\"leave\"") > 0, "Editor::CurvePoints of a mesh curve: '" + points + "'"),
                           CurveInWorld(data, points, x + 2000, y + 300, z + 11000, 20, 90),
                           Is(tubeSockets.findFirst("\"Entrance\"") >= 0 && tubeSockets.findFirst("\"Exit\"") >= 0, "Editor::Sockets of a tube has no Entrance and Exit: '" + tubeSockets + "'"),
                           EndsNear(tubeSockets, x + 4000, y, z + 11000, 3000),
                           Is(cubeSockets == "[]", "Editor::Sockets of a cube (no named points) isn't \"[]\": '" + cubeSockets + "'"),
                           Is(Editor::Sockets(-5) == "" && Editor::CurveData(-5) == "" && Editor::ItemName(-5) == "", "Editor:: item reads of a non-piece not empty"),
                           Is(name.length() < 200, "Editor::ItemName: '" + name + "'")};
        return Cleanup(All(c));
    });
    Add("editor", "Editor undo step with placed and painted pieces", "Editor::BeginUndoStep,Editor::EndUndoStep,Editor::PlacePieces,Editor::SetMaterial,Editor::GetMaterial", function() {
        const string cube = "/Game/LevelEditor/PackageAssets/MultiplayerLevelEditor/ExampleObjects/BallestPieces/BP_Prim_Cube.BP_Prim_Cube_C";
        const string red = "/Game/Art/Materials/Environment/Materials/Instances_2/MI_Env_Red_Smooth.MI_Env_Red_Smooth";
        const string blue = "/Game/Art/Materials/Environment/Materials/Instances_2/MI_Env_Blue_Smooth.MI_Env_Blue_Smooth";
        if (step == 0)
        {
            double x, y, z;
            Editor::GetLocation(piece, x, y, z);
            id2 = Editor::Pieces().length();
            if (!Editor::BeginUndoStep("api test"))
                return "Editor::BeginUndoStep false in the editor";
            array<string> classes = {cube, cube};
            array<double> transforms = {x, y, z + 7000, 0, 0, 0, 1, 1, 1, x + 1500, y, z + 7000, 0, 45, 0, 1, 2, 1};
            array<string> materials = {red, ""};
            array<int>@ made = Editor::PlacePieces(classes, transforms, materials);
            // inside the step: the second piece painted by its id (the editor lists it only once the step ends), and
            // what the editor's library doesn't have refused
            bool painted = made.length() == 2 && made[1] >= 0 && Editor::SetMaterial(made[1], blue);
            bool notLibrary = made.length() == 2 && made[1] >= 0 && !Editor::SetMaterial(made[1], "/Game/Art/Materials/Masters/M_Glass.M_Glass");
            array<string> notPiece = {"/Script/Engine.PointLight"};
            array<double> one = {x, y, z + 7000, 0, 0, 0, 1, 1, 1};
            array<int>@ refused = Editor::PlacePieces(notPiece, one, materials);
            Editor::EndUndoStep();
            array<int> placed;
            for (uint i = 0; i < made.length(); i++)
                if (made[i] >= 0)
                    placed.insertLast(made[i]);
            for (uint i = 0; i < refused.length(); i++)
                if (refused[i] >= 0)
                    placed.insertLast(refused[i]);
            uGroupPieces = placed;          // taken away if anything fails
            if (made.length() != 2 || made[0] < 0 || made[1] < 0)
                return Cleanup("Editor::PlacePieces placed " + placed.length() + " of 2");
            array<string> c = {Is(painted, "Editor::SetMaterial false for a piece placed in the same step"),
                               Is(notLibrary, "Editor::SetMaterial took a material that isn't the editor's library's"),
                               Is(refused.length() == 1 && refused[0] == -1, "Editor::PlacePieces placed a class that isn't a piece")};
            string result = All(c);
            if (result != PASS)
                return Cleanup(result);
            id1 = made[0];
            id3 = made[1];
            t0 = Host::Time();
            step = 1;
            return WAIT;
        }
        if (step == 1)
        {
            if (Elapsed() < 1)
                return WAIT;
            double sx, sy, sz, pitch, yaw, roll;
            Editor::GetScale(id3, sx, sy, sz);
            Editor::GetRotation(id3, pitch, yaw, roll);
            string first = Editor::GetMaterial(id1), second = Editor::GetMaterial(id3);
            array<string> c = {Is(first == "MI_Env_Red_Smooth", "Editor::PlacePieces/GetMaterial: the first piece shows '" + first + "', want MI_Env_Red_Smooth"),
                               Is(second == "MI_Env_Blue_Smooth", "Editor::SetMaterial/GetMaterial: the second piece shows '" + second + "', want MI_Env_Blue_Smooth"),
                               Near(sy, 2, "Editor::PlacePieces: the second piece's scale y", 0.001),
                               Near(yaw, 45, "Editor::PlacePieces: the second piece's yaw", 0.01)};
            string result = All(c);
            if (result != PASS)
                return Cleanup(result);
            Editor::Undo();                 // the whole step in one undo
            t0 = Host::Time();
            step = 2;
            return WAIT;
        }
        if (step == 2)
        {
            if (Elapsed() < 1)
                return WAIT;
            if (int(Editor::Pieces().length()) != id2)
            {
                Editor::Redo();             // (back as they were, then taken away)
                return Cleanup("Editor::BeginUndoStep: one Editor::Undo left " + Editor::Pieces().length() + " pieces, want " + id2);
            }
            Editor::Redo();
            t0 = Host::Time();
            step = 3;
            return WAIT;
        }
        if (step == 3)
        {
            if (Elapsed() < 1)
                return WAIT;
            if (int(Editor::Pieces().length()) != id2 + 2)
                return Cleanup("Editor::BeginUndoStep: one Editor::Redo gave " + Editor::Pieces().length() + " pieces, want " + (id2 + 2));
            // the redone pieces as they were placed: red at z + 7000, blue turned 45 and twice as deep 1500 along
            double x, y, z, px, py, pz;
            Editor::GetLocation(piece, x, y, z);
            array<int>@ all = Editor::Pieces();
            int a = -1, b = -1;
            for (uint i = 0; i < all.length(); i++)
            {
                if (Editor::PieceClass(all[i]) != "BP_Prim_Cube_C" || !Editor::GetLocation(all[i], px, py, pz) || Abs(pz - z - 7000) > 0.5 || Abs(py - y) > 0.5)
                    continue;
                if (Abs(px - x) < 0.5)
                    a = all[i];
                else if (Abs(px - x - 1500) < 0.5)
                    b = all[i];
            }
            double sx = 0, sy = 0, sz = 0, pitch = 0, yaw = 0, roll = 0;
            Editor::GetScale(b, sx, sy, sz);
            Editor::GetRotation(b, pitch, yaw, roll);
            array<string> c = {Is(a >= 0 && b >= 0, "Editor::Redo of the step: the pieces aren't back where they were placed"),
                               Is(Editor::GetMaterial(a) == "MI_Env_Red_Smooth", "Editor::Redo of the step: the first piece shows '" + Editor::GetMaterial(a) + "'"),
                               Is(Editor::GetMaterial(b) == "MI_Env_Blue_Smooth", "Editor::Redo of the step: the second piece shows '" + Editor::GetMaterial(b) + "'"),
                               Near(sy, 2, "Editor::Redo of the step: the second piece's scale y", 0.001),
                               Near(yaw, 45, "Editor::Redo of the step: the second piece's yaw", 0.01)};
            string redone = All(c);
            if (redone != PASS)
                return Cleanup(redone);
            Editor::Undo();                 // the map as it was
            t0 = Host::Time();
            step = 4;
            return WAIT;
        }
        if (Elapsed() < 1)
            return WAIT;
        if (int(Editor::Pieces().length()) != id2)
            return Cleanup("Editor::Undo after the redo left " + Editor::Pieces().length() + " pieces, want " + id2);
        return PASS;
    });
    Add("editor", "Editor groups", "Editor::GroupSelection,Editor::NameSelectionGroup,Editor::SelectionGroupName", function() {
        const string cube = "/Game/LevelEditor/PackageAssets/MultiplayerLevelEditor/ExampleObjects/BallestPieces/BP_Prim_Cube.BP_Prim_Cube_C";
        if (step == 0)
        {
            double x, y, z;
            Editor::GetLocation(piece, x, y, z);
            // two placed as a named group, two more on their own (grouped below through the selection)
            array<string> classes = {cube, cube};
            array<double> together = {x, y, z + 9000, 0, 0, 0, 1, 1, 1, x + 1500, y, z + 9000, 0, 0, 0, 1, 1, 1};
            array<double> apart = {x, y + 1500, z + 9000, 0, 0, 0, 1, 1, 1, x + 1500, y + 1500, z + 9000, 0, 0, 0, 1, 1, 1};
            array<string> none;
            array<int>@ grouped = Editor::PlacePieces(classes, together, none, "ApiGroup");
            array<int>@ loose = Editor::PlacePieces(classes, apart, none);
            array<int> all;
            for (uint i = 0; i < grouped.length(); i++)
                if (grouped[i] >= 0)
                    all.insertLast(grouped[i]);
            for (uint i = 0; i < loose.length(); i++)
                if (loose[i] >= 0)
                    all.insertLast(loose[i]);
            uGroupPieces = all;
            if (all.length() != 4)
                return Cleanup("Editor::PlacePieces placed " + all.length() + " of 4");
            t0 = Host::Time();
            step = 1;
            return WAIT;
        }
        if (Elapsed() < 1)
            return WAIT;
        // a group is named and renamed with all of its pieces selected (as the editor selects a group)
        array<int> both = {uGroupPieces[0], uGroupPieces[1]};
        Editor::Select(both);
        string placedName = Editor::SelectionGroupName();
        bool renamed = Editor::NameSelectionGroup("ApiGroupRenamed");
        string renamedName = Editor::SelectionGroupName();
        bool tooLong = !Editor::NameSelectionGroup("ANameFarLongerThanAnyGroupNameMayBeWhichIsPastSixtyFourCharactersLong");
        bool spaced = !Editor::NameSelectionGroup("api group");
        // the two placed on their own, grouped through the selection
        array<int> pair = {uGroupPieces[2], uGroupPieces[3]};
        Editor::Select(pair);
        bool groupedAgain = Editor::GroupSelection("ApiPair");
        string pairName = Editor::SelectionGroupName();
        array<int> nothing;
        Editor::Select(nothing);
        string noneName = Editor::SelectionGroupName();
        Cleanup("");
        array<string> c = {Is(placedName == "ApiGroup", "Editor::PlacePieces with a group / SelectionGroupName: '" + placedName + "', want 'ApiGroup'"),
                           Is(renamed && renamedName == "ApiGroupRenamed", "Editor::NameSelectionGroup: '" + renamedName + "'"),
                           Is(tooLong, "Editor::NameSelectionGroup took a name over 64 characters"),
                           Is(spaced, "Editor::NameSelectionGroup took a name with a space (the editor allows letters and digits only)"),
                           Is(groupedAgain && pairName == "ApiPair", "Editor::GroupSelection: '" + pairName + "', want 'ApiPair'"),
                           Is(noneName == "", "Editor::SelectionGroupName with nothing selected: '" + noneName + "'")};
        return All(c);
    });
    // Two pieces saved as a prefab through the game's own saveprefab (asked before replacing it), copied with Write,
    // the copy placed with spawnprefab (in front of the camera, its pieces selected), that placement undone, and both
    // files deleted. The map is never saved.
    Add("editor", "Prefabs save, read, write, place and delete", "Prefabs::Folder,Prefabs::ValidName,Prefabs::List,Prefabs::Read,Prefabs::Write,Prefabs::Save,Prefabs::Spawn,Prefabs::Delete,Editor::MoveSelection", function() {
        if (step == 0)
        {
            array<int>@ pieces = Editor::Pieces();
            array<int> two;
            for (uint i = 0; i < pieces.length() && two.length() < 2; i++)
                if (Editor::PieceClass(pieces[i]) != "MP_PlayerStart_C")
                    two.insertLast(pieces[i]);
            if (two.length() < 2)
                return "Prefabs: the map needs two pieces besides the start pad";
            Editor::Select(two);
            string reply, reply2, reply3;
            bool saved = Prefabs::Save("api_tests_prefab", true, reply);
            bool again = Prefabs::Save("api_tests_prefab", false, reply2);
            bool over = Prefabs::Save("api_tests_prefab", true, reply3);
            string text = Prefabs::Read("api_tests_prefab");
            string copied = Prefabs::Write("api_tests_copy", text);
            array<string> c = {Is(Prefabs::Folder().findLast("Prefabs\\") == int(Prefabs::Folder().length()) - 8, "Prefabs::Folder '" + Prefabs::Folder() + "'"),
                               Is(Prefabs::ValidName("a_b-1") && !Prefabs::ValidName("a b") && !Prefabs::ValidName(""), "Prefabs::ValidName"),
                               Is(saved, "Prefabs::Save false: " + reply), Is(!again && reply2.findFirst("already") >= 0,   // "already exists"; 0.4.3: "There's already a prefab called"
                                "Prefabs::Save without overwrite: " + reply2),
                               Is(over, "Prefabs::Save with overwrite false: " + reply3), Is(Json::Count(text, "items") == 2, "Prefabs::Read: " + Json::Count(text, "items") + " items"),
                               Is(copied == "", "Prefabs::Write: " + copied), Is(Prefabs::Write("bad name", text) != "", "Prefabs::Write took a bad name"),
                               Is(Prefabs::Write("api_tests_bad", "{\"format\":\"BallestPrefab\"}") != "", "Prefabs::Write took a file with no pieces"),
                               Is(Prefabs::List().find("api_tests_copy") >= 0, "Prefabs::List lacks the copy")};
            string failed = All(c);
            if (failed != PASS)
                return failed;
            id3 = Editor::HistoryMoves();
            string spawned;
            array<int>@ made = Prefabs::Spawn("api_tests_copy", spawned);
            array<int>@ sel = Editor::Selection();
            if (made.length() != 2 || sel.length() != 2)
                return "Prefabs::Spawn made " + made.length() + ", selected " + sel.length() + ": " + spawned;
            double ax, ay, az, bx, by, bz;
            Editor::GetLocation(made[1], ax, ay, az);
            bool moved = Editor::MoveSelection(100, 0, 50);
            Editor::GetLocation(made[1], bx, by, bz);
            if (!moved || Math::abs(bx - ax - 100) > 0.5 || Math::abs(by - ay) > 0.5 || Math::abs(bz - az - 50) > 0.5
                || Editor::Selection().length() != 2)
                return "Editor::MoveSelection " + moved + ": moved by " + (bx - ax) + "," + (by - ay) + "," + (bz - az);
            id1 = made[0];
            id2 = made[1];
            d1 = ax; d2 = ay; d3 = az;
            Editor::Undo();                 // the move
            t0 = Host::Time();
            step = 1;
            return WAIT;
        }
        if (Elapsed() < 1)
            return WAIT;
        if (step == 1)
        {
            double cx, cy, cz;
            if (!Editor::GetLocation(id2, cx, cy, cz) || Abs(cx - d1) > 0.5 || Abs(cy - d2) > 0.5 || Abs(cz - d3) > 0.5)
                return "Editor::Undo of Editor::MoveSelection: the piece is at " + cx + "," + cy + "," + cz + ", want " + d1 + "," + d2 + "," + d3;
            Editor::Undo();                 // the prefab
            t0 = Host::Time();
            step = 2;
            return WAIT;
        }
        if (Editor::Pieces().find(id1) >= 0 || Editor::Pieces().find(id2) >= 0)
            return "Editor::Undo of Prefabs::Spawn: the prefab's pieces are still there";
        string r1, r2;
        bool gone1 = Prefabs::Delete("api_tests_prefab", r1), gone2 = Prefabs::Delete("api_tests_copy", r2);
        array<int> none;
        Editor::Select(none);
        array<string> c = {Is(gone1 && gone2, "Prefabs::Delete: " + r1 + " / " + r2), Is(Prefabs::List().find("api_tests_copy") < 0, "Prefabs::List still has the copy"),
                           Is(Prefabs::Read("api_tests_copy") == "", "Prefabs::Read of a deleted prefab")};
        return All(c);
    });
    // The game can't place a prefab inside an open undo step (#57): refused with a reason, and nothing is placed.
    Add("editor", "Prefabs spawn refused inside an undo step", "Prefabs::Spawn,Editor::BeginUndoStep,Editor::EndUndoStep", function() {
        array<int>@ pieces = Editor::Pieces();
        array<int> two;
        for (uint i = 0; i < pieces.length() && two.length() < 2; i++)
            if (Editor::PieceClass(pieces[i]) != "MP_PlayerStart_C")
                two.insertLast(pieces[i]);
        Editor::Select(two);
        string reply, spawned, r;
        if (!Prefabs::Save("api_tests_step", true, reply))
            return "Prefabs::Save false: " + reply;
        uint count = Editor::Pieces().length();
        if (!Editor::BeginUndoStep("api prefab step"))
            return "Editor::BeginUndoStep false in the editor";
        array<int>@ made = Prefabs::Spawn("api_tests_step", spawned);
        Editor::EndUndoStep();
        Prefabs::Delete("api_tests_step", r);
        array<int> none;
        Editor::Select(none);
        array<string> c = {Is(made.length() == 0, "Prefabs::Spawn inside an undo step returned " + made.length() + " pieces"),
                           Is(spawned.findFirst("undo step") >= 0, "Prefabs::Spawn inside an undo step says '" + spawned + "'"),
                           Is(Editor::Pieces().length() == count, "Prefabs::Spawn inside an undo step left " + Editor::Pieces().length() + " pieces, want " + count)};
        return All(c);
    });
    // A window as a tab of its own in the editor's left panel: shut until opened, open after OpenTab.
    Add("editor", "Window as an editor tab", "UI::Window.DockInEditorTab,UI::Window.IsTabOpen,UI::Window.OpenTab", function() {
        if (step == 0)
        {
            @tabWin = UI::CreateWindow();
            tabWin.DockInEditorTab("/Game/Art/UI/Textures/T_List_Icon.T_List_Icon");
            tabWin.AddText("api tests tab", 16);
            t0 = Host::Time();
            step = 1;
            return WAIT;
        }
        if (step == 1)
        {
            if (Elapsed() < 0.5)
                return WAIT;
            if (tabWin.IsTabOpen())
                return "UI::Window.IsTabOpen true before it was opened";
            tabWin.OpenTab();
            t0 = Host::Time();
            step = 2;
            return WAIT;
        }
        if (Elapsed() < 0.5)
            return WAIT;
        bool open = tabWin.IsTabOpen();
        tabWin.visible = false;
        return Is(open, "UI::Window.IsTabOpen false after OpenTab");
    });
    // A piece pasted out of the way is replaced by another: the old one goes and the new one comes in one step, and one
    // undo takes the new one away again. Then a replace with no classes only deletes.
    Add("editor", "Editor replace pieces", "Editor::ReplacePieces", function() {
        if (step == 0)
        {
            double x, y, z;
            Editor::GetLocation(piece, x, y, z);
            array<string> classes = {Editor::PieceClass(piece)};
            array<double> first = {x, y, z + 7000, 0, 0, 0, 1, 1, 1};
            array<int>@ made = Editor::SpawnPieces(classes, first);
            if (made.length() != 1)
                return "Editor::SpawnPieces made " + made.length();
            id2 = Editor::Pieces().length();
            array<int> old = {made[0]};
            array<double> second = {x, y, z + 8000, 0, 0, 0, 1, 1, 1};
            array<int>@ now = Editor::ReplacePieces(old, classes, second);
            if (now.length() != 1)
                return "Editor::ReplacePieces made " + now.length();
            id1 = now[0];
            t0 = Host::Time();
            step = 1;
            return WAIT;
        }
        if (step == 1)
        {
            if (Elapsed() < 1)
                return WAIT;
            if (int(Editor::Pieces().length()) != id2 || Editor::Pieces().find(id1) < 0)
                return "Editor::ReplacePieces: " + Editor::Pieces().length() + " pieces (want " + id2 + "), new piece there " + (Editor::Pieces().find(id1) >= 0);
            id3 = Editor::HistoryMoves();
            Editor::Undo();
            t0 = Host::Time();
            step = 2;
            return WAIT;
        }
        if (step == 2)
        {
            if (Elapsed() < 1)
                return WAIT;
            if (Editor::HistoryMoves() != id3 + 1 || int(Editor::Pieces().length()) != id2 || Editor::Pieces().find(id1) >= 0)
                return "Editor::ReplacePieces: one undo left " + Editor::Pieces().length() + " pieces (want " + id2 + "), new piece there " + (Editor::Pieces().find(id1) >= 0);
            double x, y, z, px, py, pz;
            Editor::GetLocation(piece, x, y, z);
            array<int>@ all = Editor::Pieces();
            bool back = false;
            for (uint i = 0; i < all.length() && !back; i++)
                back = Editor::PieceClass(all[i]) == Editor::PieceClass(piece) && Editor::GetLocation(all[i], px, py, pz) &&
                       Abs(px - x) < 0.5 && Abs(py - y) < 0.5 && Abs(pz - z - 7000) < 0.5;
            if (!back)
                return "Editor::ReplacePieces: the undo didn't bring the replaced piece back at z + 7000";
            Editor::Redo();
            t0 = Host::Time();
            step = 3;
            return WAIT;
        }
        if (step == 3)
        {
            if (Elapsed() < 1)
                return WAIT;
            array<int>@ pieces = Editor::Pieces();
            int last = pieces[pieces.length() - 1];
            array<int> gone = {last};
            array<string> noClasses;
            array<double> noTransforms;
            if (Editor::ReplacePieces(gone, noClasses, noTransforms).length() != 0)
                return "Editor::ReplacePieces with no classes made pieces";
            id1 = last;
            t0 = Host::Time();
            step = 4;
            return WAIT;
        }
        if (Elapsed() < 1)
            return WAIT;
        array<int> none;
        Editor::Select(none);
        return Is(int(Editor::Pieces().length()) == id2 - 1 && Editor::Pieces().find(id1) < 0,
                  "Editor::ReplacePieces with no classes: " + Editor::Pieces().length() + " pieces, want " + (id2 - 1));
    });
    Add("editor", "Editor modes", "Editor::SetTabCycling,Editor::SetRotateAroundCenter,Editor::SetRotateMode,Editor::GetRotateMode", function() {
        Editor::RotateMode before = Editor::GetRotateMode();
        Editor::SetRotateMode(Editor::RotateMirrored);
        bool mirrored = Editor::GetRotateMode() == Editor::RotateMirrored;
        Editor::SetRotateAroundCenter(true);
        bool center = Editor::GetRotateMode() == Editor::RotateAroundCenter;
        Editor::SetRotateMode(before);
        Editor::SetTabCycling(true);
        Editor::SetTabCycling(false);
        array<string> c = {Is(mirrored, "Editor::GetRotateMode after Editor::SetRotateMode(Mirrored)"), Is(center, "Editor::GetRotateMode after Editor::SetRotateAroundCenter(true)")};
        return All(c);
    });
    Add("editor", "Editor toolbar and key list", "Editor::AddToolbarChoice,Editor::ToolbarChoice,Editor::SetToolbarChoice,Editor::AddHotkey", function() {
        if (step == 0)
        {
            array<string> options = {"api one", "api two"};
            choice = Editor::AddToolbarChoice("/Game/Art/UI/Textures/Editor/t_rotateIcon.t_rotateIcon", options, 0);
            if (choice < 0)
                return "Editor::AddToolbarChoice " + choice;
            Editor::AddHotkey("/Game/Art/UI/Textures/KeyboardMouse/keyboard_t.keyboard_t", "api key row");
            step = 1;
            return WAIT;
        }
        if (step == 1)
        {
            if (!LogSince("hotkey row 'api key row' added"))
                return Elapsed() > 5 ? "Editor::AddHotkey: the key row was not added" : WAIT;
            Editor::SetToolbarChoice(choice, 1);
            step = 2;
            return WAIT;
        }
        return Is(Editor::ToolbarChoice(choice) == 1, "Editor::ToolbarChoice " + Editor::ToolbarChoice(choice) + " after Editor::SetToolbarChoice(1)");
    }, 10);
    Add("editor", "Editor piece budget", "Editor::BudgetLimit,Editor::BudgetUsed,Editor::SetBudgetLimit", function() {
        int own = Editor::BudgetLimit();
        int used = Editor::BudgetUsed();
        array<string> c = {Is(own > 0, "Editor::BudgetLimit " + own),
                           // 0 since the game's 2026-10-06 update: its budget is off and it no longer counts (pieces still cost 1)
                           Is(used >= 0 && used <= int(Editor::Pieces().length()), "Editor::BudgetUsed " + used + " with " + Editor::Pieces().length() + " pieces"),
                           Is(Editor::SetBudgetLimit(own + 1234) && Editor::BudgetLimit() == own + 1234, "Editor::SetBudgetLimit: limit " + Editor::BudgetLimit() + " after setting " + (own + 1234))};
        Editor::SetBudgetLimit(0);
        c.insertLast(Is(Editor::BudgetLimit() == own, "Editor::SetBudgetLimit(0): limit " + Editor::BudgetLimit() + ", want the game's " + own));
        return All(c);
    });
    Add("editor", "Editor clicks", "Editor::NextClick", function() {
        int p, flags;
        bool was;
        while (Editor::NextClick(p, flags, was)) {}
        return "SKIP: a click on the world needs the real mouse (the pick traces from the cursor)";
    });
    Add("editortest", "Race::FreezeBall in a test run", "Race::FreezeBall", function() {
        double x, y, z;
        if (!Race::BallPosition(x, y, z))
            return "no ball position";
        if (step == 0)
        {
            Race::FreezeBall(true);
            step = 1;
            return WAIT;
        }
        if (step == 1)
        {
            if (!LogSince("froze the player's ball"))
                return Elapsed() > 3 ? "Race::FreezeBall(true): the ball was not frozen in a test run" : WAIT;
            d1 = x;
            d2 = y;
            d3 = z;
            Console::Run("post 87 1000");
            t0 = Host::Time();
            step = 2;
            return WAIT;
        }
        if (step == 2)
        {
            if (Elapsed() < 2)
                return WAIT;
            double moved = Math::sqrt((x - d1) * (x - d1) + (y - d2) * (y - d2) + (z - d3) * (z - d3));
            if (moved > 1)
                return "Race::FreezeBall: the frozen ball moved " + moved + " cm with W held";
            Race::FreezeBall(false);
            step = 3;
            return WAIT;
        }
        return LogSince("given back (input, physics)") ? PASS : (Elapsed() > 5 ? "Race::FreezeBall(false): the ball was not given back" : WAIT);
    }, 12);
    Add("editortest", "Hud::HideEditor", "Hud::HideEditor", function() {
        if (step == 0)
        {
            Hud::HideEditor(true);
            step = 1;
            return WAIT;
        }
        if (step == 1)
        {
            if (Elapsed() < 1)
                return WAIT;
            Hud::HideEditor(false);
            step = 2;
            return WAIT;
        }
        double x, y, z;
        return Elapsed() < 2 ? WAIT : Is(Editor::IsTesting() && Race::BallPosition(x, y, z), "Hud::HideEditor: the test run ended");
    }, 8);
    Add("editortest", "Editor test run", "Editor::IsTesting,Race::BallPosition", function() {
        double x, y, z;
        array<string> c = {Is(Editor::IsTesting(), "Editor::IsTesting false in a test run"), Is(Race::BallPosition(x, y, z), "Race::BallPosition false in a test run")};
        return All(c);
    });
}

// --- host 0.26.0: local maps, ball velocity, solid models, hidden pieces, Net, Json, Steam identity, leaderboard
// sources, split references, local records, replays as text ----------------------------------------------------------
UI::FooterButton@ menuButton;

void RegisterLocalMapsNetSources()
{
    Add("core", "Json reads values by path", "Json::Has,Json::String,Json::Number,Json::Bool,Json::Count,Json::Quote", function() {
        const string j = '{"a":{"b":[10,{"c":"x"}],"t":true},"n":2.5,"s":"hi"}';
        string q = Json::Quote('say "hi"\n');
        array<string> c = {Is(Json::Has(j, "a.b.1.c") && !Json::Has(j, "a.z"), "Json::Has"),
                           Is(Json::String(j, "a.b.1.c") == "x" && Json::String(j, "s") == "hi" && Json::String(j, "missing", "fb") == "fb", "Json::String"),
                           Is(Json::String(j, "n") == "2.5" && Json::String(j, "a.b.0") == "10" && Json::String(j, "a.t") == "true" && Json::String('{"p":0.1}', "p") == "0.1",
                              "Json::String of numbers and a bool: '" + Json::String(j, "n") + "' '" + Json::String(j, "a.b.0") + "' '" + Json::String(j, "a.t") + "' '" + Json::String('{"p":0.1}', "p") + "'"),
                           Is(Json::String(j, "a", "fb") == "fb", "Json::String of an object did not give the fallback"),
                           Near(Json::Number(j, "n"), 2.5, "Json::Number"), Near(Json::Number(j, "a.b.0"), 10, "Json::Number (array item)"),
                           Near(Json::Number(j, "s", 7), 7, "Json::Number of a string (fallback)"), Near(Json::Number(j, "missing", -1), -1, "Json::Number of a missing path (fallback)"),
                           Is(Json::Bool(j, "a.t") && Json::Bool(j, "x", true), "Json::Bool"),
                           Is(Json::Count(j, "a.b") == 2 && Json::Count(j, "a") == 2 && Json::Count(j, "n") == -1, "Json::Count"),
                           Is(q == '"say \\"hi\\"\\u000a"', "Json::Quote gave " + q),
                           Is(!Json::Has("not json", ""), "Json::Has true for text that isn't JSON")};
        return All(c);
    });
    Add("core", "Steam identity and web tickets", "Steam::OwnId,Steam::PersonaName,Steam::RequestWebTicket,Steam::WebTicketState,Steam::WebTicket,Steam::WebTicketIdentity", function() {
        string own = Steam::OwnId();
        if (own.length() < 15)
            return "Steam::OwnId '" + own + "'";
        if (step == 0)
        {
            Steam::PersonaName(own);            // asks Steam if it doesn't know yet
            step = 1;
            return WAIT;
        }
        if (Steam::PersonaName(own) == "")
            return Elapsed() > 5 ? "Steam::PersonaName of the player is empty" : WAIT;
        // In a sandboxed test copy Steam's ticket call is one of the blocks: refused, an error state, no ticket.
        // The identity is always the plugin's own, whatever is asked for.
        bool asked = Steam::RequestWebTicket("some-other-service");
        string state = Steam::WebTicketState();
        array<string> c = {Is(Steam::WebTicketIdentity() == "ballest-plugin:" + ME, "Steam::WebTicketIdentity '" + Steam::WebTicketIdentity() + "'"),
                           Is(LogSince("ballest-plugin:" + ME) && !LogSince("'some-other-service'"), "Steam::RequestWebTicket: not asked for the plugin's own identity"),
                           Is(asked ? (state == "pending" || state == "ready") : state.findFirst("error") == 0, "Steam::WebTicketState '" + state + "' after RequestWebTicket " + asked),
                           Is(asked || Steam::WebTicket() == "", "Steam::WebTicket not empty after a refused request")};
        return All(c);
    });
    Add("core", "Net: declared domains only", "Net::Get,Net::Post,Net::Send,Net::SaveBody,Net::Refusal,Net::Domains,Net::Done,Net::Status,Net::Body,Net::Error,Net::Forget,Plugins::NetDomains", function() {
        if (step == 0)
        {
            // info.toml also declares 127.0.0.1, localhost, printer.local and intranet: left out when the plugin loaded
            array<string>@ d = Net::Domains();
            array<string>@ listed = Plugins::NetDomains(MyPlugin());
            array<string> c = {Is(d.length() == 1 && d[0] == "example.com", "Net::Domains (info.toml [net]) has " + d.length() + " hosts"),
                               Is(listed.length() == 1 && listed[0] == "example.com", "Plugins::NetDomains of this plugin"),
                               Is(Net::Get("https://127.0.0.1/") == 0 && Net::Get("https://localhost/") == 0, "Net::Get to the player's own computer"),
                               Is(Net::Get("https://example.org/") == 0 && Net::Refusal().findFirst("example.org") >= 0, "Net::Get to an undeclared host: " + Net::Refusal()),
                               Is(Net::Get("http://example.com/") == 0, "Net::Get over plain http"),
                               Is(Net::Get("https://example.com:8443/") == 0, "Net::Get on another port"),
                               Is(Net::Get("https://user@example.com/") == 0, "Net::Get with user info"),
                               Is(Net::Get("https://sub.example.com/") == 0, "Net::Get to a subdomain"),
                               Is(Net::Post("https://example.org/", "{}") == 0, "Net::Post to an undeclared host"),
                               Is(Net::Get("https://example.com/", "bad token\r\nX: y") == 0, "Net::Get with a bearer that isn't a token"),
                               Is(Net::Send("TRACE", "https://example.com/") == 0, "Net::Send with a method it doesn't send"),
                               Is(Net::Send("GET", "https://example.com/", "{}") == 0 && Net::Send("DELETE", "https://example.com/", "{}") == 0, "Net::Send of a GET or DELETE with a body"),
                               Is(Net::Send("POST", "https://example.com/", "x", "text/html") == 0, "Net::Send as text/html"),
                               Is(Net::Send("POST", "https://example.com/", "x", "multipart/form-data; boundary=a b") == 0, "Net::Send with a boundary that isn't one"),
                               Is(Net::Send("PATCH", "https://example.org/", "{}") == 0, "Net::Send to an undeclared host"),
                               Is(Net::SaveBody(999999, "x.png") == "", "Net::SaveBody of an unknown id"),
                               Is(!Net::Done(999999) && Net::Status(999999) == 0 && Net::Body(999999) == "" && Net::Error(999999) == "no such request", "Net:: on an unknown id")};
            string r = All(c);
            if (r != PASS)
                return r;
            id1 = Net::Get("https://example.com/");
            if (id1 <= 0)
                return "Net::Get to the declared host refused: " + Net::Refusal();
            step = 1;
            return WAIT;
        }
        if (!Net::Done(id1))
            return Elapsed() > 15 ? "Net::Done still false after 15 s" : WAIT;
        int status = Net::Status(id1);
        string body = Net::Body(id1), error = Net::Error(id1);
        string saved = Net::SaveBody(id1, "example.txt");
        bool badNames = Net::SaveBody(id1, "..\\x.txt") == "" && Net::SaveBody(id1, "x.exe") == "" && Net::SaveBody(id1, ".x.txt") == "";
        Net::Forget(id1);
        array<string> c = {Is(status == 200, "Net::Status " + status + " (" + error + ")"),
                           Is(body.findFirst("Example Domain") >= 0, "Net::Body without the page's text"),
                           Is(saved.findFirst("\\cache\\api-tests\\example.txt") >= 0, "Net::SaveBody wrote '" + saved + "'"),
                           Is(badNames, "Net::SaveBody took a path, an .exe or a hidden name"),
                           Is(Net::Error(id1) == "no such request", "Net::Forget kept the request")};
        return All(c);
    }, 25);
    Add("core", "Screen capture", "Screen::Capture,Screen::CaptureState", function() {
        if (step == 0)
        {
            if (Screen::Capture("../outside") || Screen::Capture(""))
                return "Screen::Capture took a name that isn't plain";
            if (!Screen::Capture("apitest-shot"))
                return "Screen::Capture refused: " + Screen::CaptureState();
            if (Screen::Capture("apitest-again"))
                return "Screen::Capture started a second capture while one was under way";
            step = 1;
            return WAIT;
        }
        string state = Screen::CaptureState();
        if (state == "pending")
            return Elapsed() > 15 ? "Screen::CaptureState still pending after 15 s" : WAIT;
        return Is(state.findFirst("done: ") == 0 && state.findFirst("\\cache\\api-tests\\apitest-shot.png") >= 0, "Screen::CaptureState: " + state);
    }, 20);
    Add("core", "UI menu button", "UI::AddMenuButton,UI::MainMenuShown", function() {
        if (@menuButton is null)
            @menuButton = UI::AddMenuButton("api test entry");
        if (@menuButton is null)
            return "UI::AddMenuButton gave null";
        if (!UI::MainMenuShown())
            return Elapsed() > 5 ? "UI::MainMenuShown false on the main menu" : WAIT;
        return Is(!menuButton.Clicked(), "the menu entry was clicked by nobody");
    });
    Add("core", "Tracks local maps: folder, install, refusals", "Tracks::LocalFolder,Tracks::InstallLocalMap,Tracks::InstallLocalMapAs,Tracks::OpenLocal,Tracks::OpenLocalList,Tracks::OpenState", function() {
        string folder = Tracks::LocalFolder();
        int first = Tracks::InstallLocalMap("Map_LevelEditorMain&apitest_AnythingGoes.balledit");
        int again = Tracks::InstallLocalMap("Map_LevelEditorMain&apitest_AnythingGoes.balledit");
        int published = Tracks::InstallLocalMap("Map_LevelEditorMain&apitestpub_AnythingGoes.balledit");
        string pubState = Tracks::OpenState();
        int notMap = Tracks::InstallLocalMap("shapes.txt");
        string notMapState = Tracks::OpenState();
        int outside = Tracks::InstallLocalMap("../plugin-manager/info.toml");
        string outsideState = Tracks::OpenState();
        int asNew = Tracks::InstallLocalMapAs("apitest_as.balledit", "Map_LevelEditorMain&apitest as_AnythingGoes.balledit");
        int asAgain = Tracks::InstallLocalMapAs("apitest_as.balledit", "Map_LevelEditorMain&apitest as_AnythingGoes.balledit");
        int asPublished = Tracks::InstallLocalMapAs("apitestpub_as.balledit", "Map_LevelEditorMain&apitest aspub_AnythingGoes.balledit");
        int asBadTarget = Tracks::InstallLocalMapAs("apitest_as.balledit", "..\\Map_LevelEditorMain&x_AnythingGoes.balledit");
        string asBadTargetState = Tracks::OpenState();
        int asNotMap = Tracks::InstallLocalMapAs("apitest_as.balledit", "notamap.txt");
        bool missing = Tracks::OpenLocal("no such map of the api tests");
        string missingState = Tracks::OpenState();
        bool escaped = Tracks::OpenLocal("../Map_LevelEditorMain&x_AnythingGoes.balledit");
        array<string> none = {"no such map of the api tests"};
        bool listed = Tracks::OpenLocalList(none, 0);
        bool badIndex = Tracks::OpenLocalList(none, 3);
        array<string> c = {Is(folder.findFirst("UserSavedMaps") >= 0, "Tracks::LocalFolder '" + folder + "'"),
                           Is(first >= 0 && again == 0, "Tracks::InstallLocalMap answered " + first + " then " + again + " (" + Tracks::OpenState() + ")"),
                           Is(published == -1 && pubState.findFirst("published") >= 0, "Tracks::InstallLocalMap of a published map: " + published + " " + pubState),
                           Is(notMap == -1 && outside == -1, "Tracks::InstallLocalMap of a file that isn't a map: " + notMap + ", " + outside),
                           Is(notMapState.findFirst("error: not an editor map file") == 0, "Tracks::OpenState after a file that isn't a map: " + notMapState),
                           Is(outsideState.findFirst("error: not a file in the plugin's own folder") == 0, "Tracks::OpenState after a path outside the plugin: " + outsideState),
                           Is(asBadTargetState.findFirst("error: the target isn't") == 0, "Tracks::OpenState after a bad target: " + asBadTargetState),
                           Is(asNew >= 0 && asAgain == 0, "Tracks::InstallLocalMapAs answered " + asNew + " then " + asAgain),
                           Is(asPublished == -1 && asBadTarget == -1 && asNotMap == -1, "Tracks::InstallLocalMapAs refusals: " + asPublished + ", " + asBadTarget + ", " + asNotMap),
                           Is(!missing && missingState.findFirst("error") == 0, "Tracks::OpenLocal of a missing map: " + missingState),
                           Is(!escaped, "Tracks::OpenLocal took a path out of the maps folder"),
                           Is(!listed && !badIndex, "Tracks::OpenLocalList of missing maps / a bad index answered true")};
        return All(c);
    });
    Add("core", "Tracks temporary maps are plugin-owned", "Tracks::CreateTemporaryMap,Tracks::RemoveTemporaryMap", function() {
        string local = Plugins::ReadFile("apitest_as.balledit");
        string published = Plugins::ReadFile("apitestpub_as.balledit");
        string first = Tracks::CreateTemporaryMap("api test first", local);
        string same = Tracks::CreateTemporaryMap("api test first", local);
        string updated = Tracks::CreateTemporaryMap("api test first", local + " ");
        string updatedAgain = Tracks::CreateTemporaryMap("api test first", local + " ");
        string second = Tracks::CreateTemporaryMap("api test second", local);
        string malformed = Tracks::CreateTemporaryMap("api test malformed", "{}");
        string refusedPublished = Tracks::CreateTemporaryMap("api test published", published);
        bool notOwned = Tracks::RemoveTemporaryMap("Map_LevelEditorMain&PluginTemp_000000000000000000000000.balledit");
        bool removedFirst = Tracks::RemoveTemporaryMap(first);
        bool removedAgain = Tracks::RemoveTemporaryMap(first);
        bool removedSecond = Tracks::RemoveTemporaryMap(second);
        array<string> c = {Is(first != "" && same == first && updated == first && updatedAgain == first && second != "" && second != first,
                              "temporary map names: '" + first + "', '" + same + "', '" + updated + "', '" + updatedAgain + "', '" + second + "'"),
                           Is(malformed == "" && refusedPublished == "", "temporary maps accepted malformed or published JSON"),
                           Is(!notOwned, "Tracks::RemoveTemporaryMap removed an unowned name"),
                           Is(removedFirst && !removedAgain && removedSecond, "temporary map removal did not enforce ownership")};
        return All(c);
    });
    Add("core", "Race local records and ball velocity off a map", "Race::LocalRecordTime,Race::ClearLocalRecord,Race::SuppressLocalRecords,Race::RunTainted,Race::BallVelocity,Race::AddBallVelocity", function() {
        string why;
        bool tainted = Race::RunTainted(why);
        double vx, vy, vz;
        array<string> c = {Is(Race::LocalRecordTime("no such level of the api tests") == -1, "Race::LocalRecordTime of an unknown level not -1"),
                           Is(!Race::ClearLocalRecord("no such level of the api tests"), "Race::ClearLocalRecord took a level that isn't the player's own map"),
                           Is(!Race::SuppressLocalRecords("apitestpub"), "Race::SuppressLocalRecords took a published map"),
                           Is(!tainted || why != "", "Race::RunTainted true without a reason"),
                           Is(!Race::BallVelocity(vx, vy, vz), "Race::BallVelocity true with no ball"),
                           Is(!Race::AddBallVelocity(0, 0, 100), "Race::AddBallVelocity true with no ball")};
        return All(c);
    });

    Add("race", "Race ball velocity refused on a live map", "Race::BallVelocity,Race::AddBallVelocity", function() {
        double x, y, z;
        if (!Race::BallVelocity(x, y, z))
            return "Race::BallVelocity false in a race";
        double nan = Math::sqrt(-1);
        array<string> c = {Is(!Race::AddBallVelocity(0, 0, 500), "Race::AddBallVelocity pushed the ball on a published map"),
                           Is(!Race::AddBallVelocity(0, 0, nan), "Race::AddBallVelocity took NaN")};
        return All(c);
    });
    Add("race", "Draw::Collide refused on a live map", "Draw::Collide", function() {
        int model = Draw::Model(Plugins::Folder() + "shapes.txt");
        if (model <= 0)
            return "Draw::Model(shapes.txt) " + model;
        bool solid = Draw::Collide(model);
        bool off = Draw::Collide(model, false);
        bool notMine = Draw::Collide(model + 100000);
        Draw::Remove(model);
        array<string> c = {Is(!solid, "Draw::Collide made a model solid on a published map"), Is(off, "Draw::Collide(false) false"),
                           Is(!notMine, "Draw::Collide took an id that isn't a model of this plugin's")};
        return All(c);
    });
    Add("race", "Runs::Replay and replay balls", "Runs::Replay,Ghosts::ReplayBall,Ghosts::PlaceReplayBall,Ghosts::ReplayTime,Ghosts::ReplayName", function() {
        if (Runs::Count() == 0)
            return "no run kept";
        string replay = Runs::Replay(0);
        if (!Json::Has(replay, "locations"))
            return "Runs::Replay(0) isn't the game's ghost JSON (" + replay.length() + " bytes)";
        int id = Ghosts::ReplayBall(replay);
        if (id <= 0)
            return "Ghosts::ReplayBall " + id;
        array<string> c = {Is(Runs::Replay(-1) == "" && Runs::Replay(100000) == "", "Runs::Replay of a run that isn't there"),
                           Is(Ghosts::PlaceReplayBall(id, 0.5), "Ghosts::PlaceReplayBall false"),
                           Is(Ghosts::ReplayTime(id) > 0, "Ghosts::ReplayTime " + Ghosts::ReplayTime(id)),
                           Is(Ghosts::ReplayName(id) == Json::String(replay, "username"), "Ghosts::ReplayName '" + Ghosts::ReplayName(id) + "'"),
                           Is(Ghosts::ReplayBall("not a replay") == 0, "Ghosts::ReplayBall took text that isn't a replay"),
                           Is(Ghosts::ReplayTime(id + 100000) == -1, "Ghosts::ReplayTime of an unknown id")};
        Draw::Remove(id);
        // the ball is gone, and its replay's time and name with it
        c.insertLast(Is(Ghosts::ReplayTime(id) == -1 && Ghosts::ReplayName(id) == "",
                        "Ghosts::ReplayTime/ReplayName after Draw::Remove: " + Ghosts::ReplayTime(id) + " '" + Ghosts::ReplayName(id) + "'"));
        return All(c);
    });
    Add("race", "Race split reference", "Race::SetSplitReference,Race::ClearSplitReference", function() {
        if (step == 0)
        {
            // an invalid split is refused with the whole call (nothing set), so no split moves to another checkpoint
            array<double> bad = {5.0, 0.0, 9.5};
            if (Race::SetSplitReference(Race::TrackKey(), bad, 12.25))
                return "Race::SetSplitReference took a split of 0";
            array<double> splits = {5.0, 9.5};
            if (!Race::SetSplitReference(Race::TrackKey(), splits, 12.25))
                return "Race::SetSplitReference refused valid splits";
            mark = Log::LineCount();
            Console::Run("splitref");
            step = 1;
            return WAIT;
        }
        if (step == 1)
        {
            if (!LogSince("12.25"))
                return Elapsed() > 4 ? "Race::SetSplitReference: the host's splitref status doesn't show it" : WAIT;
            Race::ClearSplitReference();
            mark = Log::LineCount();
            Console::Run("splitref");
            step = 2;
            t0 = Host::Time();
            return WAIT;
        }
        if (Elapsed() < 1.5)
            return WAIT;
        return Is(!LogSince("12.25"), "Race::ClearSplitReference: the host still shows the reference");
    }, 10);
    Add("race", "Leaderboard source refused on a live map", "Leaderboard::SetSource,Leaderboard::ClearSource,Leaderboard::SourceShown,Leaderboard::SetRowGhost,Leaderboard::ClearRowGhost,Leaderboard::RowGhost,Leaderboard::WatchRowReplay,Leaderboard::SetOwnReplay", function() {
        // The test map is a published workshop map: a source never applies there (only the player's own
        // never-published maps), so the game's own board and ghosts stay.
        array<string> names = {"api source 1", "api source 2"};
        array<double> times = {11.5, 13.25};
        array<int> ranks = {1, 2};
        array<bool> ghosts = {false, false};
        if (step == 0)
        {
            mark = Log::LineCount();
            Leaderboard::SetSource(Race::TrackKey(), "api tests", names, times, ranks, 1, ghosts);
            array<string> c = {Is(!Leaderboard::SetOwnReplay(""), "Leaderboard::SetOwnReplay answered true on a published map"),
                               Is(!Leaderboard::SetRowGhost(0, "76561190000000001", "{}"), "Leaderboard::SetRowGhost answered true on a published map"),
                               Is(!Leaderboard::WatchRowReplay(0, "76561190000000001", "{}"), "Leaderboard::WatchRowReplay answered true on a published map"),
                               Is(!Leaderboard::ClearRowGhost(), "Leaderboard::ClearRowGhost with no row ghost answered true"),
                               Is(Leaderboard::RowGhost() == "", "Leaderboard::RowGhost '" + Leaderboard::RowGhost() + "' with none"),
                               Is(LogSince("source refused"), "Leaderboard::SetSource: no refusal logged on a published map")};
            string r = All(c);
            if (r != PASS)
            {
                Leaderboard::ClearSource();
                return r;
            }
            Console::Run("rowstab");
            step = 1;
            t0 = Host::Time();
            return WAIT;
        }
        if (step == 1)
        {
            if (Elapsed() < 2)
                return WAIT;
            bool shown = Leaderboard::SourceShown();
            Leaderboard::ClearSource();
            Console::Run("rowstab");
            return Is(!shown, "Leaderboard::SourceShown true on a published map");
        }
        return PASS;
    }, 15);
    Add("race", "Editor::HideByMaterial refused in a race of a live map", "Editor::HideByMaterial", function() {
        mark = Log::LineCount();
        int hidden = Editor::HideByMaterial("/Game/Art/Materials/Masters/M_CheckpointLight");
        return Is(hidden == 0, "Editor::HideByMaterial hid " + hidden + " pieces in a race of a published map");
    });

    Add("editor", "Draw::Collide on the player's own map", "Draw::Collide", function() {
        int model = Draw::Model(Plugins::Folder() + "shapes.txt");
        if (model <= 0)
            return "Draw::Model(shapes.txt) " + model;
        bool solid = Draw::Collide(model);
        bool off = Draw::Collide(model, false);
        Draw::Remove(model);
        array<string> c = {Is(solid, "Draw::Collide false in the editor of an unpublished map"), Is(off, "Draw::Collide(false) false")};
        return All(c);
    });
    // Pieces of its own in a material no other piece of the map has, deselected (so on Ballest 0.4.3 they go dormant)
    // before they're hidden: every one of them is counted, and given back by ShowAll.
    Add("editor", "Editor pieces hidden by material", "Editor::HideByMaterial,Editor::ShowAll", function() {
        const string cube = "/Game/LevelEditor/PackageAssets/MultiplayerLevelEditor/ExampleObjects/BallestPieces/BP_Prim_Cube.BP_Prim_Cube_C";
        const string red = "/Game/Art/Materials/Environment/Materials/Instances_2/MI_Env_Red_Smooth.MI_Env_Red_Smooth";
        if (step == 0)
        {
            if (Editor::HideByMaterial("/Game/NoSuch/M_NoSuch") != 0 || Editor::HideByMaterial("") != 0)
                return "Editor::HideByMaterial hid pieces for a material no piece has";
            id2 = 0;                                // the map's own red pieces, if any
            array<int>@ all = Editor::Pieces();
            for (uint i = 0; i < all.length(); i++)
                for (int k = 0; k < 4; k++)
                    if (Editor::GetMaterial(all[i], k) == red)
                    {
                        id2++;
                        break;
                    }
            double x, y, z;
            Editor::GetLocation(piece, x, y, z);
            array<string> classes = {cube, cube, cube};
            array<double> transforms = {x, y + 3000, z + 12000, 0, 0, 0, 1, 1, 1, x + 1500, y + 3000, z + 12000, 0, 0, 0, 1, 1, 1,
                                        x + 3000, y + 3000, z + 12000, 0, 0, 0, 1, 1, 1};
            array<string> materials = {red, red, red};
            array<int>@ made = Editor::PlacePieces(classes, transforms, materials);
            uGroupPieces = made;
            if (made.length() != 3 || made.find(-1) >= 0)
                return Cleanup("Editor::PlacePieces placed " + made.length());
            array<int> none;
            Editor::Select(none);
            t0 = Host::Time();
            step = 1;
            return WAIT;
        }
        if (Elapsed() < 1)
            return WAIT;
        int hidden = Editor::HideByMaterial(red);
        int again = Editor::HideByMaterial(red);
        int shown = Editor::ShowAll();
        array<string> c = {Near(hidden, id2 + 3, "Editor::HideByMaterial of the red pieces (3 placed, " + id2 + " on the map)", 0),
                           Near(again, hidden, "Editor::HideByMaterial again (counts them again)", 0),
                           Is(shown > 0 && Editor::ShowAll() == 0, "Editor::ShowAll showed " + shown + " after " + hidden + " pieces were hidden, then not 0")};
        return Cleanup(All(c));
    }, 10);
    Add("editor", "Race local records of the player's own map", "Race::LocalRecordTime,Race::ClearLocalRecord,Race::SuppressLocalRecords", function() {
        string name = Editor::MapName();
        if (name == "")
            return "no map name";
        array<string> c = {Is(Race::SuppressLocalRecords(name), "Race::SuppressLocalRecords('" + name + "') false for the player's own unpublished map"),
                           Is(Race::ClearLocalRecord(name), "Race::ClearLocalRecord('" + name + "') false for the player's own unpublished map"),
                           Is(Race::LocalRecordTime(name) <= 0, "Race::LocalRecordTime " + Race::LocalRecordTime(name) + " after ClearLocalRecord")};
        return All(c);
    });
    Add("editortest", "Leaderboard source on the player's own map", "Leaderboard::SetSource,Leaderboard::SetOwnReplay,Leaderboard::SourceShown,Leaderboard::ExtraRowGhostClicked,Leaderboard::ClearSource", function() {
        array<string> names = {"api source 1", "api source 2"};
        array<double> times = {11.5, 13.25};
        array<int> ranks = {1, 2};
        array<bool> ghosts = {false, false};
        Leaderboard::SetSource(Race::TrackKey(), "api tests", names, times, ranks, 1, ghosts);
        bool own = Leaderboard::SetOwnReplay("");
        bool clicked = Leaderboard::ExtraRowGhostClicked() == -1;
        Leaderboard::ClearSource();
        array<string> c = {Is(own, "Leaderboard::SetOwnReplay('') false in a test run of the player's own unpublished map"),
                           Is(clicked, "Leaderboard::ExtraRowGhostClicked with no click"),
                           Is(!Leaderboard::SourceShown(), "Leaderboard::SourceShown true after ClearSource")};
        return All(c);
    });
    Add("editortest", "Race::AddBallVelocity in a test run", "Race::AddBallVelocity,Race::BallVelocity,Race::RunTainted", function() {
        double x, y, z;
        if (!Race::BallVelocity(x, y, z))
            return "Race::BallVelocity false in a test run";
        if (step == 0)
        {
            d1 = z;
            if (!Race::AddBallVelocity(0, 0, 800))
                return "Race::AddBallVelocity refused in a test run of the player's own unpublished map";
            step = 1;
            return WAIT;
        }
        if (z < d1 + 300)
            return Elapsed() > 2 ? "Race::BallVelocity z " + z + " after a push of 800 (was " + d1 + ")" : WAIT;
        string why;
        bool tainted = Race::RunTainted(why);
        return Is(!tainted || why.findFirst("pushed") < 0, "Race::RunTainted counts the plugin's own push: " + why);
    }, 8);
}
