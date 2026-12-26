#include <Geode/Geode.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/utils/file.hpp>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <sstream>
#include <unordered_map>
#include <set>

using namespace geode::prelude;

struct Press { int start, end, player; };            // нажатие в тиках
struct Macro { std::vector<Press> presses; std::vector<CCPoint> route[2]; };   // route: ломаная, по которой лететь
struct Sample { CCPoint p[2]; CCRect hit[2]; bool dual; };
// объект с группой: запоминаем, где он был в каждый момент (move, toggle и т.п.)
struct Mover { GameObject* obj; std::vector<std::pair<int, CCRect>> keys; };

class MacroEditor;

struct EdState {
    Macro macro;
    std::vector<Macro> undo;
    std::vector<Sample> path;          // где был игрок на каждом тике
    std::vector<uint8_t> inputs;       // какие кнопки были зажаты
    float lastY[2] = {0.f, 0.f};
    int held = 0;
    bool editing = false, simulating = false, playing = false, stepping = false;
    bool injecting = false, died = false, won = false, used = false;
    CCPoint deathPos;
    int deathTick = 0;
    std::vector<Mover> movers;
    std::unordered_map<GameObject*, size_t> moverOf;
    std::set<int> bad[2];              // отрезки линии, по которым пролететь не вышло
    int probe = -1, probeIndex = 0;    // проверка окна тайминга
    Press probeBase = {0, 0, 0};
    std::vector<bool> probeAlive;
    std::string probeText;
    MacroEditor* editor = nullptr;
} M;

static int tickOf(GJBaseGameLayer* layer) {
    return static_cast<int>(layer->m_gameState.m_currentProgress);
}

static bool isPlay(GJBaseGameLayer* layer) {
    return static_cast<GJBaseGameLayer*>(PlayLayer::get()) == layer;
}

static auto macroPath(PlayLayer* pl) {
    return Mod::get()->getSaveDir() / (std::string(pl->m_level->m_levelName) + ".studio");
}

static void saveMacro(PlayLayer* pl) {
    std::ostringstream out;
    out << M.macro.presses.size() << '\n';
    for (auto& p : M.macro.presses) out << p.start << ' ' << p.end << ' ' << p.player << '\n';
    for (auto& route : M.macro.route) {
        out << route.size() << '\n';
        for (auto& v : route) out << v.x << ' ' << v.y << '\n';
    }
    if (!geode::utils::file::writeString(macroPath(pl), out.str()))
        geode::log::warn("could not save the macro");
}

static void loadMacro(PlayLayer* pl) {
    M.macro = {};
    M.undo.clear();
    M.probeText.clear();
    auto result = geode::utils::file::readString(macroPath(pl));
    if (!result) return;
    std::istringstream in(std::move(result).unwrap());
    size_t n = 0;
    if (!(in >> n)) return;
    M.macro.presses.resize(n);
    for (auto& p : M.macro.presses) in >> p.start >> p.end >> p.player;
    for (auto& route : M.macro.route) {
        size_t m = 0;
        if (!(in >> m)) return;
        route.resize(m);
        for (auto& v : route) in >> v.x >> v.y;
    }
}

static CCRect rectNow(GameObject* obj) {
    return obj->m_isGroupDisabled ? CCRect(0, 0, 0, 0) : obj->getObjectRect();
}

static CCRect rectAt(Mover const& m, int tick) {
    auto it = std::upper_bound(m.keys.begin(), m.keys.end(), tick,
        [](int t, std::pair<int, CCRect> const& k) { return t < k.first; });
    return it == m.keys.begin() ? m.keys.front().second : std::prev(it)->second;
}

// прогоняет макрос в настоящей игре и записывает путь
static void startSim(PlayLayer* pl) {
    M.simulating = false;
    pl->resetLevelFromStart();
    M.path.clear();
    M.inputs.clear();
    M.died = M.won = false;
    M.bad[0].clear();
    M.bad[1].clear();
    M.movers.clear();
    M.moverOf.clear();
    for (auto obj : CCArrayExt<GameObject*>(pl->m_objects)) {
        if (obj->m_groupCount <= 0) continue;
        M.moverOf[obj] = M.movers.size();
        M.movers.push_back({obj, {{0, rectNow(obj)}}});
    }
    M.lastY[0] = pl->m_player1->getPositionY();
    M.lastY[1] = pl->m_player2->getPositionY();
    M.simulating = true;
}

// варианты сдвига нажатия: от -12 до +12 тиков
static void finishSim(PlayLayer* pl) {
    M.simulating = false;
    if (M.probe >= 0 && M.probeIndex < static_cast<int>(M.macro.presses.size())) {
        M.probeAlive.push_back(!M.died || M.deathTick >= M.probeBase.end + 200);
        auto& press = M.macro.presses[M.probeIndex];
        if (++M.probe < 25) {
            int shift = M.probe - 12;
            press.start = std::max(1, M.probeBase.start + shift);
            press.end = std::max(press.start + 2, M.probeBase.end + shift);
            return startSim(pl);
        }
        press = M.probeBase;
        M.probe = -1;
        int count = 0, run = 0;
        for (bool alive : M.probeAlive) {
            run = alive ? run + 1 : 0;
            count = std::max(count, run);
        }
        M.probeText = count == 0 ? "window: NONE (impossible)" :
            fmt::format("window: {}{} ticks = {:.1f} ms", count, count == 25 ? "+" : "", count * 1000.f / 240.f);
        return startSim(pl);
    }
    pl->resetLevelFromStart();
}

class MacroEditor : public CCLayerColor {
public:
    PlayLayer* m_pl = nullptr;
    CCDrawNode* m_draw = nullptr;
    CCLabelBMFont* m_info = nullptr;
    CCPoint m_cam, m_down, m_last;
    float m_zoom = 1.2f;
    int m_scrub = -1, m_point = -1;     // тик под мышкой и выбранная точка линии
    int m_drag = -1, m_selected = -1, m_player = 0;
    bool m_dragEnd = false, m_moved = false, m_lineMode = false;

    static MacroEditor* create(PlayLayer* pl) {
        auto ret = new MacroEditor();
        if (ret->setup(pl)) {
            ret->autorelease();
            return ret;
        }
        delete ret;
        return nullptr;
    }

    bool setup(PlayLayer* pl) {
        if (!CCLayerColor::initWithColor({0, 0, 0, 255})) return false;
        m_pl = pl;
        auto size = CCDirector::get()->getWinSize();
        m_draw = CCDrawNode::create();
        this->addChild(m_draw);
        m_info = CCLabelBMFont::create("", "bigFont.fnt");
        m_info->setScale(0.3f);
        m_info->setPosition({size.width / 2, size.height - 12});
        this->addChild(m_info);

        auto menu = CCMenu::create();
        menu->setPosition({0, 0});
        menu->setTouchPriority(-501);
        char const* names[] = {"+", "-", "Undo", "Delete", "Re-press", "Line", "P1/P2", "Window", "Play", "Close"};
        for (int i = 0; i < 10; i++) {
            auto sprite = ButtonSprite::create(names[i]);
            sprite->setScale(0.42f);
            auto button = CCMenuItemSpriteExtra::create(sprite, this, menu_selector(MacroEditor::onButton));
            button->setTag(i);
            button->setPosition({size.width * (i + 0.5f) / 10.f, 18.f});
            menu->addChild(button);
        }
        this->addChild(menu);
        this->setTouchEnabled(true);
        this->setKeypadEnabled(true);
        this->scheduleUpdate();
        return true;
    }

    void registerWithTouchDispatcher() override {
        CCDirector::get()->getTouchDispatcher()->addTargetedDelegate(this, -500, true);
    }

    CCPoint toScreen(CCPoint w) {
        auto size = CCDirector::get()->getWinSize();
        return ccp((w.x - m_cam.x) * m_zoom + size.width / 2, (w.y - m_cam.y) * m_zoom + size.height / 2);
    }

    CCPoint toWorld(CCPoint s) {
        auto size = CCDirector::get()->getWinSize();
        return ccp((s.x - size.width / 2) / m_zoom + m_cam.x, (s.y - size.height / 2) / m_zoom + m_cam.y);
    }

    void line(CCPoint a, CCPoint b, ccColor4F color, float width = 0.5f) {
        m_draw->drawSegment(a, b, width, color);
    }

    void rectLines(CCPoint lo, CCPoint hi, ccColor4F color) {
        line(lo, ccp(hi.x, lo.y), color);
        line(ccp(hi.x, lo.y), hi, color);
        line(hi, ccp(lo.x, hi.y), color);
        line(ccp(lo.x, hi.y), lo, color);
    }

    void handle(CCPoint c, float r, ccColor4F color) {
        rectLines(c - ccp(r, r), c + ccp(r, r), color);
    }

    CCPoint pointAt(int tick, int player) {
        if (M.path.empty()) return ccp(-1000, -1000);
        int i = std::clamp(tick, 0, static_cast<int>(M.path.size()) - 1);
        return toScreen(M.path[i].p[player]);
    }

    // ближайшая точка траектории к мышке
    int nearestTick(CCPoint at, int player, float& distance) {
        int best = -1;
        distance = 1e9f;
        for (int i = 0; i < static_cast<int>(M.path.size()); i++) {
            float d = ccpDistance(at, toScreen(M.path[i].p[player]));
            if (d < distance) { distance = d; best = i; }
        }
        return best;
    }

    // наводишь мышку на траекторию: виден уровень и хитбокс в этот момент
    void update(float) override {
        if (M.simulating || m_drag >= 0) return;
        float distance;
        int tick = nearestTick(geode::cocos::getMousePos(), m_player, distance);
        if (distance > 25) tick = -1;
        if (tick == m_scrub) return;
        m_scrub = tick;
        redraw();
    }

    // тик, на котором игрок доберётся до этого места по горизонтали
    int tickAtX(float x) {
        auto it = std::lower_bound(M.path.begin(), M.path.end(), x,
            [](Sample const& s, float v) { return s.p[0].x < v; });
        return static_cast<int>(it - M.path.begin());
    }

    void redraw() {
        m_draw->clear();
        auto size = CCDirector::get()->getWinSize();

        // хитбоксы уровня
        for (auto obj : CCArrayExt<GameObject*>(m_pl->m_objects)) {
            auto type = obj->m_objectType;
            if (obj == m_pl->m_anticheatSpike || type == GameObjectType::Decoration ||
                type == GameObjectType::Modifier || type == GameObjectType::Special ||
                type == GameObjectType::EnterEffectObject) continue;
            CCRect rect = obj->getObjectRect();
            bool moved = false;
            auto found = M.moverOf.find(obj);
            if (found != M.moverOf.end()) {          // показываем уже сдвинутым
                auto& mover = M.movers[found->second];
                int tick = m_scrub >= 0 ? m_scrub : tickAtX(rect.getMidX());
                auto base = mover.keys.front().second;
                rect = rectAt(mover, tick);
                moved = !rect.equals(base);
                if (moved && base.size.width > 0)   // тусклый след старого места
                    rectLines(toScreen(base.origin),
                        toScreen(ccp(base.getMaxX(), base.getMaxY())), ccc4f(0.3f, 0.3f, 0.3f, 1.f));
                if (rect.size.width <= 0) continue;   // выключен toggle триггером
            }
            auto center = toScreen(ccp(rect.getMidX(), rect.getMidY()));
            if (center.x < -80 || center.x > size.width + 80 || center.y < -80 || center.y > size.height + 80) continue;

            ccColor4F color = ccc4f(0.2f, 0.9f, 1.f, 1.f);      // порталы, орбы, пады
            if (type == GameObjectType::Solid || type == GameObjectType::Slope ||
                type == GameObjectType::Breakable) color = ccc4f(0.65f, 0.3f, 1.f, 1.f);
            if (type == GameObjectType::Hazard || type == GameObjectType::AnimatedHazard)
                color = ccc4f(1.f, 0.25f, 0.35f, 1.f);

            if (obj->m_objectRadius > 0.f) {
                float r = obj->m_objectRadius * obj->getScale() * m_zoom;
                for (int i = 0; i < 16; i++) {
                    float a = i * 0.3927f, b = (i + 1) * 0.3927f;
                    line(center + ccp(std::cos(a) * r, std::sin(a) * r),
                         center + ccp(std::cos(b) * r, std::sin(b) * r), color);
                }
            } else {
                rectLines(toScreen(rect.origin),
                          toScreen(ccp(rect.origin.x + rect.size.width, rect.origin.y + rect.size.height)), color);
            }
        }

        // траектории: жёлтая (и оранжевая для второго), толстая там, где зажато
        bool two = m_pl->m_level->m_twoPlayerMode;
        for (int i = 2; i < static_cast<int>(M.path.size()); i += 2) {
            for (int p = 0; p < 2; p++) {
                if (p == 1 && !M.path[i].dual) continue;
                auto a = toScreen(M.path[i - 2].p[p]), b = toScreen(M.path[i].p[p]);
                if (ccpDistance(a, b) > 150) continue;          // телепорт
                bool pressed = M.inputs[i] & (1 << (two ? p : 0));
                line(a, b, p == 0 ? ccc4f(1, 1, 0, 1) : ccc4f(1, 0.6f, 0, 1), pressed ? 1.6f : 0.6f);
            }
        }

        if (M.died && !M.simulating) {                          // крестик на месте смерти
            auto c = toScreen(M.deathPos);
            auto red = ccc4f(1, 0.2f, 0.2f, 1);
            line(c + ccp(-7, -7), c + ccp(7, 7), red, 1.5f);
            line(c + ccp(-7, 7), c + ccp(7, -7), red, 1.5f);
        }

        for (int i = 0; i < static_cast<int>(M.macro.presses.size()); i++) {
            auto& press = M.macro.presses[i];
            float r = i == m_selected ? 6.f : 3.5f;
            handle(pointAt(press.start, press.player), r, ccc4f(1, 1, 1, 1));
            handle(pointAt(press.end, press.player), r, ccc4f(0.2f, 1, 0.3f, 1));
        }
        for (int p = 0; p < 2; p++) {
            auto& route = M.macro.route[p];
            for (int i = 0; i < static_cast<int>(route.size()); i++) {
                bool bad = M.bad[p].count(i) > 0;
                if (i + 1 < static_cast<int>(route.size()))
                    line(toScreen(route[i]), toScreen(route[i + 1]),
                        bad ? ccc4f(1, 0, 0, 1) : ccc4f(1, 1, 1, 0.8f), bad ? 1.2f : 0.5f);
                handle(toScreen(route[i]), p == m_player && i == m_point ? 5.f : 2.5f, ccc4f(1, 1, 1, 1));
            }
        }
        if (m_scrub >= 0 && m_scrub < static_cast<int>(M.path.size())) {   // хитбокс игрока
            auto& s = M.path[m_scrub];
            for (int p = 0; p < (s.dual ? 2 : 1); p++)
                rectLines(toScreen(s.hit[p].origin),
                    toScreen(ccp(s.hit[p].getMaxX(), s.hit[p].getMaxY())), ccc4f(1, 1, 1, 1));
        }

        std::string status = M.probe >= 0 ? fmt::format("testing {}/25", M.probe + 1) :
            M.simulating ? std::string("calculating...") :
            M.probeText.size() ? M.probeText : std::string(M.died ? "dies at X" : M.won ? "COMPLETE" : "");
        auto text = fmt::format("P{}  {}  {}", m_player + 1,
            m_lineMode ? "LINE: click to add / drag points" : "click path = press", status);
        m_info->setString(text.c_str());
    }

    bool ccTouchBegan(CCTouch* touch, CCEvent*) override {
        m_down = m_last = touch->getLocation();
        m_moved = false;
        m_drag = -1;
        if (M.simulating) return true;
        if (m_lineMode) {
            auto& route = M.macro.route[m_player];
            m_point = -1;
            for (int i = 0; i < static_cast<int>(route.size()); i++) {
                if (ccpDistance(m_down, toScreen(route[i])) >= 9) continue;
                M.undo.push_back(M.macro);
                m_drag = m_point = i;
                break;
            }
        } else {
            for (int i = 0; i < static_cast<int>(M.macro.presses.size()); i++) {
                auto& press = M.macro.presses[i];
                bool end = ccpDistance(m_down, pointAt(press.end, press.player)) < 9;
                if (end || ccpDistance(m_down, pointAt(press.start, press.player)) < 9) {
                    M.undo.push_back(M.macro);
                    m_drag = m_selected = i;
                    m_dragEnd = end;
                    break;
                }
            }
        }
        redraw();
        return true;
    }

    void ccTouchMoved(CCTouch* touch, CCEvent*) override {
        auto at = touch->getLocation();
        if (ccpDistance(at, m_down) > 4) m_moved = true;
        if (m_drag >= 0 && m_lineMode) {
            M.macro.route[m_player][m_drag] = toWorld(at);
        } else if (m_drag >= 0 && !M.path.empty()) {
            auto& press = M.macro.presses[m_drag];
            float distance;
            int tick = nearestTick(at, press.player, distance);
            // правее конца траектории: считаем по горизонтали
            auto tail = toScreen(M.path.back().p[press.player]);
            if (m_dragEnd && at.x > tail.x)
                tick = static_cast<int>(M.path.size()) + static_cast<int>((at.x - tail.x) / m_zoom / 1.3f);
            if (m_dragEnd) press.end = std::max(tick, press.start + 2);
            else press.start = std::min(tick, press.end - 2);
        } else if (m_moved) {
            m_cam = m_cam - ccp((at.x - m_last.x) / m_zoom, (at.y - m_last.y) / m_zoom);
        }
        m_last = at;
        redraw();
    }

    void sortRoute() {
        auto& route = M.macro.route[m_player];
        std::sort(route.begin(), route.end(), [](CCPoint const& a, CCPoint const& b) { return a.x < b.x; });
    }

    void changed() {
        M.probeText.clear();
        m_scrub = -1;
        startSim(m_pl);
    }

    void ccTouchEnded(CCTouch* touch, CCEvent*) override {
        if (M.simulating) return;
        auto at = touch->getLocation();
        if (m_drag >= 0) {
            m_drag = -1;
            if (m_lineMode) sortRoute();
            changed();
        } else if (!m_moved && m_lineMode) {           // новая точка продолжает линию
            M.undo.push_back(M.macro);
            M.macro.route[m_player].push_back(toWorld(at));
            sortRoute();
            changed();
        } else if (!m_moved) {
            float distance;
            int tick = nearestTick(at, m_player, distance);
            m_selected = -1;
            if (tick >= 0 && distance < 14) {
                M.undo.push_back(M.macro);
                M.macro.presses.push_back({tick, tick + 24, m_player});
                m_selected = static_cast<int>(M.macro.presses.size()) - 1;
                changed();
            }
        }
        redraw();
    }

    void onButton(CCObject* sender) {
        int id = static_cast<CCNode*>(sender)->getTag();
        if (M.simulating && id >= 2 && id != 9) return;
        auto& presses = M.macro.presses;
        bool valid = m_selected >= 0 && m_selected < static_cast<int>(presses.size());
        bool edit = false;
        if (id == 0) m_zoom *= 1.3f;
        if (id == 1) m_zoom /= 1.3f;
        if (id == 2 && !M.undo.empty()) {
            M.macro = M.undo.back();
            M.undo.pop_back();
            m_selected = -1;
            edit = true;
        }
        auto& route = M.macro.route[m_player];
        if (id == 3 && m_lineMode && !route.empty()) {
            M.undo.push_back(M.macro);
            bool picked = m_point >= 0 && m_point < static_cast<int>(route.size());
            route.erase(picked ? route.begin() + m_point : route.end() - 1);
            m_point = -1;
            edit = true;
        } else if (id == 3 && !m_lineMode && valid) {
            M.undo.push_back(M.macro);
            presses.erase(presses.begin() + m_selected);
            m_selected = -1;
            edit = true;
        }
        if (id == 4 && valid) {             // отпустить и сразу нажать снова
            M.undo.push_back(M.macro);
            Press old = presses[m_selected];
            presses.push_back({old.end + 3, old.end + 3 + (old.end - old.start), old.player});
            m_selected = static_cast<int>(presses.size()) - 1;
            edit = true;
        }
        if (id == 5) {
            m_lineMode = !m_lineMode;
            m_point = -1;
        }
        if (id == 6) m_player = 1 - m_player;
        if (id == 7 && valid) {             // насколько точным должен быть клик
            M.probe = 0;
            M.probeIndex = m_selected;
            M.probeBase = presses[m_selected];
            M.probeAlive.clear();
            presses[m_selected].start = std::max(1, M.probeBase.start - 12);
            presses[m_selected].end = std::max(presses[m_selected].start + 2, M.probeBase.end - 12);
            m_scrub = -1;
            startSim(m_pl);
        }
        if (id == 8) return close(true);
        if (id == 9) return close(false);
        if (edit) changed();
        redraw();
    }

    void close(bool play) {
        if (M.probe >= 0 && M.probeIndex < static_cast<int>(M.macro.presses.size())) {
            M.macro.presses[M.probeIndex] = M.probeBase;
            M.probe = -1;
            play = false;
        }
        saveMacro(m_pl);
        M.editing = M.simulating = false;
        M.editor = nullptr;
        M.playing = play;
        m_pl->resetLevelFromStart();
        if (!play) PlatformToolbox::hideCursor();
        this->removeFromParentAndCleanup(true);
    }

    void keyBackClicked() override {
        close(false);
    }
};

class $modify(EditorGame, GJBaseGameLayer) {
    void update(float dt) {
        if (!M.editing || M.stepping || !isPlay(this))
            return GJBaseGameLayer::update(dt);
        if (!M.simulating) return;                  // пока редактируешь, игра стоит

        auto pl = PlayLayer::get();
        auto start = std::chrono::steady_clock::now();
        M.stepping = true;
        while (std::chrono::steady_clock::now() - start < std::chrono::milliseconds(30)) {
            GJBaseGameLayer::update(1.f / 240.f);
            if (M.died || M.won || pl->m_levelEndAnimationStarted || tickOf(pl) > 100000) {
                if (pl->m_levelEndAnimationStarted) M.won = true;
                finishSim(pl);
                break;
            }
        }
        M.stepping = false;
        if (M.editor) M.editor->redraw();
    }

    void processCommands(float dt, bool isHalfTick, bool isLastTick) {
        GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);
        if (!(M.simulating || M.playing) || M.died || !isPlay(this)) return;

        auto pl = PlayLayer::get();
        int tick = tickOf(this);
        int mask = 0;
        if (M.playing) {
            if (tick < static_cast<int>(M.inputs.size())) mask = M.inputs[tick];
        } else {
            bool two = pl->m_level->m_twoPlayerMode;
            for (auto& p : M.macro.presses)
                if (tick >= p.start && tick < p.end) mask |= 1 << (two ? p.player : 0);

            PlayerObject* players[] = {pl->m_player1, pl->m_player2};
            for (int p = 0; p < 2; p++) {
                auto& route = M.macro.route[p];
                float x = players[p]->getPositionX(), y = players[p]->getPositionY();
                for (int i = 0; i + 1 < static_cast<int>(route.size()); i++) {
                    auto a = route[i], b = route[i + 1];
                    if (x < a.x || x >= b.x) continue;
                    float target = a.y + (b.y - a.y) * (x - a.x) / std::max(1.f, b.x - a.x);
                    bool want = y + (y - M.lastY[p]) * 8.f < target;   // скоро окажемся ниже линии
                    if (players[p]->m_isUpsideDown) want = !want;
                    int bit = two ? p : 0;
                    mask = want ? (mask | (1 << bit)) : (mask & ~(1 << bit));
                    if (std::abs(y - target) > 12.f && x - a.x > 30.f) M.bad[p].insert(i);
                    break;
                }
            }
            for (int i = 0; i < 2; i++) M.lastY[i] = players[i]->getPositionY();

            if (tick >= static_cast<int>(M.path.size())) {
                Sample now = {{players[0]->getPosition(), players[1]->getPosition()},
                              {players[0]->getObjectRect(), players[1]->getObjectRect()},
                              pl->m_gameState.m_isDualMode};
                M.path.resize(tick + 1, now);
                M.inputs.resize(tick + 1, static_cast<uint8_t>(mask));
            }
            if (tick % 4 == 0) {
                for (auto& mover : M.movers) {
                    auto rect = rectNow(mover.obj);
                    if (!rect.equals(mover.keys.back().second)) mover.keys.push_back({tick, rect});
                }
            }
        }

        for (int i = 0; i < 2; i++) {
            if (!((mask ^ M.held) & (1 << i))) continue;
            M.injecting = true;
            this->handleButton(mask & (1 << i), 1, i == 0);
            M.injecting = false;
        }
        M.held = mask;
    }

    void handleButton(bool down, int button, bool isPlayer1) {
        if ((M.editing || M.playing) && !M.injecting && isPlay(this)) return;
        GJBaseGameLayer::handleButton(down, button, isPlayer1);
    }
};

class $modify(EditorPlay, PlayLayer) {
    bool init(GJGameLevel* level, bool dontCreateObjects) {
        M.editing = M.simulating = M.playing = M.used = false;
        M.probe = -1;
        M.editor = nullptr;
        return PlayLayer::init(level, dontCreateObjects);
    }

    void resetLevel() {
        PlayLayer::resetLevel();
        M.held = 0;
        if (M.used) m_isTestMode = true;            // прохождение не засчитывается
        if (M.editing || M.playing) {
            m_player1->releaseAllButtons();
            m_player2->releaseAllButtons();
            GameToolbox::fast_srand(1);
        }
    }

    void destroyPlayer(PlayerObject* player, GameObject* object) {
        if (object == m_anticheatSpike) return PlayLayer::destroyPlayer(player, object);
        if (M.editing) {
            if (M.simulating && !M.died) {
                M.died = true;
                M.deathTick = tickOf(this);
                M.deathPos = player->getPosition();
            }
            return;
        }
        M.playing = false;
        PlayLayer::destroyPlayer(player, object);
    }

    void levelComplete() {
        if (M.editing) {
            M.won = true;
            return;
        }
        M.playing = false;
        if (M.used) m_isTestMode = true;
        PlayLayer::levelComplete();
    }

    void pauseGame(bool unfocused) {
        if (M.editing) return;
        PlayLayer::pauseGame(unfocused);
    }

    void onQuit() {
        M.editing = M.simulating = M.playing = false;
        M.editor = nullptr;
        M.movers.clear();
        M.moverOf.clear();
        PlayLayer::onQuit();
    }
};

class $modify(EditorPause, PauseLayer) {
    void customSetup() {
        PauseLayer::customSetup();
        if (!PlayLayer::get()) return;
        auto menu = CCMenu::create();
        menu->setPosition({70.f, CCDirector::get()->getWinSize().height / 2});
        auto sprite = ButtonSprite::create("Macro Studio");
        sprite->setScale(0.55f);
        menu->addChild(CCMenuItemSpriteExtra::create(sprite, this, menu_selector(EditorPause::onMacroEditor)));
        this->addChild(menu, 100);
    }

    void onMacroEditor(CCObject*) {
        auto pl = PlayLayer::get();
        if (pl->m_level->m_levelType != GJLevelType::Editor ||
            pl->m_isPracticeMode || pl->m_isPlatformer) {
            FLAlertLayer::create("Macro Studio",
                "Only your own editor levels, normal mode, not platformer.", "OK")->show();
            return;
        }
        this->onResume(nullptr);
        loadMacro(pl);
        M.playing = false;
        M.editing = M.used = true;
        M.editor = MacroEditor::create(pl);
        CCDirector::get()->getRunningScene()->addChild(M.editor, 1000);
        PlatformToolbox::showCursor();
        FMODAudioEngine::sharedEngine()->stopAllMusic(false);
        pl->resetLevelFromStart();
        M.editor->m_cam = pl->m_player1->getPosition() + ccp(150, 60);
        startSim(pl);
        M.editor->redraw();
    }
};
