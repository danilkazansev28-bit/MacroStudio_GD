#include <Geode/Geode.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/EditorUI.hpp>
#include <Geode/utils/file.hpp>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <sstream>
#include <unordered_map>

using namespace geode::prelude;

// макрос: для каждого игрока тики, на которых кнопка переключается (нажал / отпустил)
struct Macro { std::vector<int> t[2]; };
struct Sample { CCPoint p[2]; CCRect hit[2]; bool dual; bool fly[2]; };
struct Mover { GameObject* obj; std::vector<std::pair<int, CCRect>> keys; };

class Studio;
struct StudioState {
    Macro macro, probeBase;
    std::vector<Macro> undo, redo;
    std::vector<Sample> path, old;
    std::vector<Mover> movers;
    int held = 0, deathTick = 0, probe = -1, probeAt = 0, probePlayer = 0, probeOk = 0, probeRun = 0, openIn = 0, idle = 0;
    bool editing = false, simulating = false, playing = false, stepping = false, used = false;
    bool injecting = false, died = false, won = false, fromEditor = false;
    CCPoint deathPos;
    GameObject* killer = nullptr;
    std::string probeText;
    Studio* ui = nullptr;
} M;

static int tickOf(GJBaseGameLayer* l) { return static_cast<int>(l->m_gameState.m_currentProgress); }
static bool isPlay(GJBaseGameLayer* l) { return static_cast<GJBaseGameLayer*>(PlayLayer::get()) == l; }

static bool heldAt(int p, int tick) {
    auto& t = M.macro.t[p];
    return (std::upper_bound(t.begin(), t.end(), tick) - t.begin()) & 1;
}

static auto macroPath(PlayLayer* pl) {
    return Mod::get()->getSaveDir() / (std::string(pl->m_level->m_levelName) + ".studio2");
}

static void saveMacro(PlayLayer* pl) {
    std::ostringstream out;
    for (auto& t : M.macro.t) {
        out << t.size() << '\n';
        for (int v : t) out << v << ' ';
        out << '\n';
    }
    if (!geode::utils::file::writeString(macroPath(pl), out.str()))
        geode::log::warn("could not save the macro");
}

static void loadMacro(PlayLayer* pl) {
    M.macro = {};
    M.undo.clear();
    M.redo.clear();
    auto result = geode::utils::file::readString(macroPath(pl));
    if (!result) return;
    std::istringstream in(std::move(result).unwrap());
    for (auto& t : M.macro.t) {
        size_t n = 0;
        if (!(in >> n)) return;
        t.resize(n);
        for (int& v : t) in >> v;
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

static std::vector<Sample>& shown() {
    return M.simulating && M.old.size() > M.path.size() ? M.old : M.path;
}

static void startSim(PlayLayer* pl) {
    M.simulating = false;
    pl->resetLevelFromStart();
    if (!M.path.empty()) M.old = std::move(M.path);
    M.path.clear();
    M.movers.clear();
    M.died = M.won = false;
    M.killer = nullptr;
    M.idle = 0;
    for (auto obj : CCArrayExt<GameObject*>(pl->m_objects))
        if (obj->m_groupCount > 0) M.movers.push_back({obj, {{0, rectNow(obj)}}});
    M.simulating = true;
}

// проверка тайминга: сдвигаем выбранную точку на -12..+12 тиков
static void probeApply() {
    M.macro = M.probeBase;
    auto& t = M.macro.t[M.probePlayer];
    int shift = M.probe - 12;
    t[M.probeAt] = std::max(1, t[M.probeAt] + shift);
    std::sort(t.begin(), t.end());
}

class Studio : public CCLayer {
public:
    PlayLayer* m_pl = nullptr;
    CCNode* m_world = nullptr;              // всё в координатах уровня, двигаем как камеру
    CCDrawNode* m_boxes = nullptr;
    CCDrawNode* m_draw = nullptr;
    CCLabelBMFont* m_status = nullptr;
    std::unordered_map<GameObject*, CCSprite*> m_sprites;
    CCPoint m_cam, m_down, m_last, m_base, m_vel;
    float m_zoom = 1.2f, m_time = 0.f;
    int m_player = 0, m_sel = -1, m_drag = -1, m_from = 0, m_to = 0, m_scrub = -1;
    bool m_moved = false;

    static Studio* create(PlayLayer* pl) {
        auto ret = new Studio();
        if (ret->setup(pl)) {
            ret->autorelease();
            return ret;
        }
        delete ret;
        return nullptr;
    }

    void panel(float y, float height, float width) {
        auto bg = CCScale9Sprite::create("square02_001.png");
        bg->setContentSize({width, height});
        bg->setPosition({CCDirector::get()->getWinSize().width / 2, y});
        bg->setOpacity(150);
        this->addChild(bg, 2);
    }

    bool setup(PlayLayer* pl) {
        if (!CCLayer::init()) return false;
        m_pl = pl;
        auto size = CCDirector::get()->getWinSize();
        this->addChild(CCLayerGradient::create({28, 18, 56, 255}, {5, 5, 14, 255}));

        m_world = CCNode::create();
        this->addChild(m_world, 1);
        m_boxes = CCDrawNode::create();
        m_world->addChild(m_boxes, 2);
        m_draw = CCDrawNode::create();
        m_world->addChild(m_draw, 3);
        buildLevel();

        panel(size.height - 20, 36, size.width - 12);
        panel(30, 40, size.width - 12);
        auto title = CCLabelBMFont::create("MACRO STUDIO", "goldFont.fnt");
        title->setScale(0.55f);
        title->setAnchorPoint({0.f, 0.5f});
        title->setPosition({18.f, size.height - 20});
        this->addChild(title, 3);
        m_status = CCLabelBMFont::create("", "bigFont.fnt");
        m_status->setScale(0.3f);
        m_status->setAnchorPoint({1.f, 0.5f});
        m_status->setPosition({size.width - 18, size.height - 20});
        this->addChild(m_status, 3);

        auto menu = CCMenu::create();
        menu->setPosition({0, 0});
        menu->setTouchPriority(-501);
        std::pair<char const*, char const*> buttons[] = {
            {"Play", "GJ_button_01.png"}, {"Undo", "GJ_button_04.png"}, {"Redo", "GJ_button_04.png"},
            {"Delete", "GJ_button_06.png"}, {"Timing", "GJ_button_02.png"}, {"Hitbox", "GJ_button_05.png"},
            {"To X", "GJ_button_05.png"}, {"-", "GJ_button_04.png"}, {"+", "GJ_button_04.png"},
            {"Exit", "GJ_button_06.png"}, {"P1/P2", "GJ_button_03.png"}};
        int count = pl->m_level->m_twoPlayerMode ? 11 : 10;
        for (int i = 0; i < count; i++) {
            auto sprite = ButtonSprite::create(buttons[i].first, "bigFont.fnt", buttons[i].second, 0.7f);
            sprite->setScale(0.6f);
            auto button = CCMenuItemSpriteExtra::create(sprite, this, menu_selector(Studio::onButton));
            button->setTag(i);
            button->setPosition({size.width * (i + 0.5f) / count, 30.f});
            menu->addChild(button);
        }
        this->addChild(menu, 4);
        this->setTouchEnabled(true);
        this->setKeypadEnabled(true);
        this->scheduleUpdate();
        return true;
    }

    // настоящие спрайты объектов + тонкие хитбоксы
    void buildLevel() {
        float maxX = 600.f;
        for (auto obj : CCArrayExt<GameObject*>(m_pl->m_objects)) {
            auto type = obj->m_objectType;
            if (obj == m_pl->m_anticheatSpike || type == GameObjectType::Decoration ||
                type == GameObjectType::Modifier || type == GameObjectType::Special ||
                type == GameObjectType::EnterEffectObject) continue;
            maxX = std::max(maxX, obj->getPositionX());

            if (auto frame = obj->displayFrame()) {
                auto sprite = CCSprite::createWithSpriteFrame(frame);
                sprite->setPosition(obj->getPosition());
                sprite->setRotationX(obj->getRotationX());
                sprite->setRotationY(obj->getRotationY());
                sprite->setScaleX(std::abs(obj->getScaleX()));
                sprite->setScaleY(std::abs(obj->getScaleY()));
                sprite->setFlipX(obj->m_isFlipX);
                sprite->setFlipY(obj->m_isFlipY);
                m_world->addChild(sprite, 1);
                m_sprites[obj] = sprite;
            }
            if (obj->m_groupCount <= 0) hitbox(m_boxes, obj, 0.4f);
        }
        m_boxes->drawSegment({-300, 90}, {maxX + 600, 90}, 1.f, ccc4f(0.5f, 0.4f, 1, 1));
    }

    static void rect(CCDrawNode* node, CCRect r, ccColor4F c, float w) {
        CCPoint a = r.origin, b = ccp(r.getMaxX(), r.getMinY()), d = ccp(r.getMaxX(), r.getMaxY()),
                e = ccp(r.getMinX(), r.getMaxY());
        node->drawSegment(a, b, w, c);
        node->drawSegment(b, d, w, c);
        node->drawSegment(d, e, w, c);
        node->drawSegment(e, a, w, c);
    }

    static void circle(CCDrawNode* node, CCPoint at, float r, ccColor4F c, float w) {
        for (int i = 0; i < 16; i++) {
            float a = i * 0.3927f, b = (i + 1) * 0.3927f;
            node->drawSegment(at + ccp(std::cos(a) * r, std::sin(a) * r),
                              at + ccp(std::cos(b) * r, std::sin(b) * r), w, c);
        }
    }

    // та же форма, что у игры: круг, треугольник склона, повёрнутый прямоугольник или обычный
    static void hitbox(CCDrawNode* node, GameObject* obj, float w) {
        auto type = obj->m_objectType;
        auto color = type == GameObjectType::Hazard || type == GameObjectType::AnimatedHazard ? ccc4f(1, 0.1f, 0.15f, 1)
            : type == GameObjectType::Solid || type == GameObjectType::Slope || type == GameObjectType::Breakable
                ? ccc4f(0.15f, 0.35f, 1, 1) : ccc4f(0.15f, 1, 0.25f, 1);
        float angle = std::fmod(std::abs(obj->getRotation()), 90.f);
        if (obj->m_objectRadius > 0.f) {
            circle(node, obj->getPosition(), obj->m_objectRadius * std::abs(obj->getScale()), color, w);
        } else if (type == GameObjectType::Slope) {
            auto size = obj->getContentSize();
            float hw = size.width * std::abs(obj->getScaleX()) / 2, hh = size.height * std::abs(obj->getScaleY()) / 2;
            CCPoint v[3] = {{-hw, -hh}, {hw, -hh}, {hw, hh}};
            float a = -obj->getRotation() * 0.0174533f;
            for (auto& p : v) {
                float x = obj->m_isFlipX ? -p.x : p.x, y = obj->m_isFlipY ? -p.y : p.y;
                p = obj->getPosition() + ccp(x * std::cos(a) - y * std::sin(a), x * std::sin(a) + y * std::cos(a));
            }
            for (int i = 0; i < 3; i++) node->drawSegment(v[i], v[(i + 1) % 3], w, color);
        } else if (angle > 0.5f && angle < 89.5f && obj->getOrientedBox()) {
            obj->updateOrientedBox();
            auto box = obj->getOrientedBox();
            for (int i = 0; i < 4; i++) node->drawSegment(box->m_corners[i], box->m_corners[(i + 1) % 4], w, color);
        } else {
            rect(node, obj->getObjectRect(), color, w);
        }
    }

    void camera() {
        auto size = CCDirector::get()->getWinSize();
        m_world->setScale(m_zoom);
        m_world->setPosition(ccp(size.width / 2, size.height / 2) - ccp(m_cam.x * m_zoom, m_cam.y * m_zoom));
    }

    CCPoint toScreen(CCPoint w) {
        return m_world->getPosition() + ccp(w.x * m_zoom, w.y * m_zoom);
    }

    CCPoint toWorld(CCPoint s) {
        auto d = s - m_world->getPosition();
        return ccp(d.x / m_zoom, d.y / m_zoom);
    }

    // сколько игрок проходит за тик в конце пути
    float endSpeed(int p) {
        auto& path = shown();
        int n = static_cast<int>(path.size());
        if (n < 12) return 1.3f;
        float v = (path[n - 1].p[p].x - path[n - 11].p[p].x) / 10.f;
        return v > 0.5f ? v : 1.3f;
    }

    // где стоит точка: на пути, а если путь уже кончился, то дальше по горизонтали
    CCPoint pointAt(int tick, int p) {
        auto& path = shown();
        if (path.empty()) return ccp(-1000, -1000);
        int n = static_cast<int>(path.size());
        if (tick < n) return path[std::max(0, tick)].p[p];
        return path.back().p[p] + ccp((tick - n + 1) * endSpeed(p), 0);
    }

    // момент, когда игрок будет на этой горизонтали
    int tickForX(float x) {
        auto& path = shown();
        if (path.empty()) return 1;
        int p = m_player;
        auto it = std::lower_bound(path.begin(), path.end(), x,
            [p](Sample const& s, float v) { return s.p[p].x < v; });
        if (it != path.end()) return std::max(1, static_cast<int>(it - path.begin()));
        return static_cast<int>(path.size()) - 1 + static_cast<int>((x - path.back().p[p].x) / endSpeed(p));
    }

    int nearTick(CCPoint screen, float& distance) {
        int best = -1;
        distance = 1e9f;
        for (int i = 0; i < static_cast<int>(M.path.size()); i++) {
            float d = ccpDistance(screen, toScreen(M.path[i].p[m_player]));
            if (d < distance) { distance = d; best = i; }
        }
        return best;
    }

    void redraw() {
        m_draw->clear();
        camera();
        float w = 1.f / m_zoom;
        if (m_boxes->isVisible()) {
            for (auto& mover : M.movers) {
                if (!m_sprites.count(mover.obj)) continue;
                auto base = mover.keys.front().second;
                auto now = m_scrub >= 0 ? rectAt(mover, m_scrub) : base;
                if (now.equals(base)) hitbox(m_draw, mover.obj, 0.4f);
                else if (now.size.width > 0) rect(m_draw, now, ccc4f(0.15f, 1, 0.25f, 1), 0.4f);
            }
        }
        bool two = m_pl->m_level->m_twoPlayerMode;
        auto& path = shown();
        for (int i = 2; i < static_cast<int>(path.size()); i += 2) {
            for (int p = 0; p < 2; p++) {
                if (p == 1 && !path[i].dual) continue;
                auto a = path[i - 2].p[p], b = path[i].p[p];
                if (ccpDistance(a, b) > 120) continue;
                bool pressed = heldAt(two ? p : 0, i);
                auto color = p ? ccc4f(1, 0.55f, 0.1f, 1) : ccc4f(1, 0.95f, 0.2f, 1);
                if (pressed) m_draw->drawSegment(a, b, 4.f * w, ccc4f(0.25f, 0.2f, 0, 0.25f));
                m_draw->drawSegment(a, b, (pressed ? 1.5f : 0.8f) * w, color);
            }
        }
        for (int p = 0; p < 2; p++) {
            for (int i = 0; i < static_cast<int>(M.macro.t[p].size()); i++) {
                CCPoint at = pointAt(M.macro.t[p][i], p);
                bool selected = i == m_sel && p == m_player;
                m_draw->drawDot(at, (selected ? 6.f : 4.f) * w, i % 2 ? ccc4f(0.2f, 1, 0.45f, 1) : ccc4f(1, 1, 1, 1));
                if (selected) circle(m_draw, at, 10.f * w, ccc4f(1, 1, 1, 1), 0.7f * w);
            }
        }
        if (m_scrub >= 0 && m_scrub < static_cast<int>(M.path.size())) {
            auto& s = M.path[m_scrub];
            for (int p = 0; p < (s.dual ? 2 : 1); p++) rect(m_draw, s.hit[p], ccc4f(1, 1, 1, 1), 0.8f * w);
        }
        if (M.died && !M.simulating) {
            auto red = ccc4f(1, 0.15f, 0.2f, 1);
            if (M.killer) {                          // то, обо что разбился
                CCRect hit = M.killer->getObjectRect();
                for (auto& mover : M.movers)
                    if (mover.obj == M.killer) hit = rectAt(mover, M.deathTick);
                rect(m_draw, hit, red, 1.5f * w);
            }
            m_draw->drawSegment(M.deathPos + ccp(-10 * w, -10 * w), M.deathPos + ccp(10 * w, 10 * w), 2.f * w, red);
            m_draw->drawSegment(M.deathPos + ccp(-10 * w, 10 * w), M.deathPos + ccp(10 * w, -10 * w), 2.f * w, red);
        }
        status();
    }

    void status() {
        std::string text = M.probe >= 0 ? fmt::format("testing {}/25", M.probe + 1)
            : M.simulating ? fmt::format("calculating {:.0f}%", m_pl->getCurrentPercent())
            : !M.probeText.empty() ? M.probeText
            : M.won ? std::string("COMPLETE") : M.died ? std::string("dies at X") : std::string();
        if (text.empty()) text = "click = press (white), next click = release (green)";
        m_status->setString(text.c_str());
        m_status->setColor(M.won ? ccc3(90, 255, 130) : M.died && !M.simulating ? ccc3(255, 110, 120) : ccc3(255, 255, 255));
    }

    // анимация move / toggle объектов: тот, кто убил, красный, остальные полупрозрачные
    void update(float dt) override {
        if (M.simulating) return status();
        m_time += dt;
        float distance = 1e9f;
        int scrub = m_drag < 0 ? nearTick(geode::cocos::getMousePos(), distance) : -1;
        if (distance > 20) scrub = -1;
        if (scrub != m_scrub) {
            m_scrub = scrub;
            redraw();
        }
        for (auto& mover : M.movers) {
            auto found = m_sprites.find(mover.obj);
            if (found == m_sprites.end() || mover.keys.size() < 2) continue;
            int a = mover.keys[1].first - 4, b = mover.keys.back().first + 30;
            int tick = m_scrub >= 0 ? m_scrub : a + static_cast<int>((b - a) * std::fmod(m_time, 2.f) / 2.f);
            auto base = mover.keys.front().second, now = rectAt(mover, tick);
            auto sprite = found->second;
            sprite->setVisible(now.size.width > 0);
            if (now.size.width > 0 && base.size.width > 0)
                sprite->setPosition(mover.obj->getPosition() +
                    ccp(now.getMidX() - base.getMidX(), now.getMidY() - base.getMidY()));
            sprite->setOpacity(mover.obj == M.killer ? 255 : 130);
        }
    }

    void registerWithTouchDispatcher() override {
        CCDirector::get()->getTouchDispatcher()->addTargetedDelegate(this, -500, true);
    }

    bool ccTouchBegan(CCTouch* touch, CCEvent*) override {
        m_down = m_last = touch->getLocation();
        m_moved = false;
        m_drag = -1;
        if (M.probe >= 0) return true;
        auto& t = M.macro.t[m_player];
        float best = 9.f;                            // хватаем точку только если попали в неё
        for (int i = 0; i < static_cast<int>(t.size()); i++) {
            float d = ccpDistance(m_down, toScreen(pointAt(t[i], m_player)));
            if (d < best) { best = d; m_drag = i; }
        }
        if (m_drag < 0) return true;
        m_sel = m_drag;
        m_from = t[m_drag];
        m_base = pointAt(m_from, m_player);
        auto before = pointAt(m_from - 3, m_player);
        m_vel = ccp((m_base.x - before.x) / 3, (m_base.y - before.y) / 3);
        redraw();
        return true;
    }

    void ccTouchMoved(CCTouch* touch, CCEvent*) override {
        auto at = touch->getLocation();
        if (ccpDistance(at, m_down) > 8) m_moved = true;
        if (m_drag >= 0 && m_moved) {
            auto& path = shown();
            auto& t = M.macro.t[m_player];
            auto w = toWorld(at);
            int tick = tickForX(w.x);
            // волну и корабль можно тащить и вверх-вниз: вдоль направления полёта
            if (m_from < static_cast<int>(path.size()) && path[m_from].fly[m_player]) {
                auto d = w - toWorld(m_down);
                float len = m_vel.x * m_vel.x + m_vel.y * m_vel.y;
                if (len > 0.2f) tick = m_from + static_cast<int>((d.x * m_vel.x + d.y * m_vel.y) / len);
            }
            int lo = m_drag ? t[m_drag - 1] + 1 : 1;
            int hi = m_drag + 1 < static_cast<int>(t.size()) ? t[m_drag + 1] - 1 : 1000000;
            if (m_to != tick) M.probeText.clear();
            m_to = std::clamp(tick, lo, std::max(lo, hi));
            t[m_drag] = m_to;
            redraw();
        } else if (m_moved) {
            m_cam = m_cam - ccp((at.x - m_last.x) / m_zoom, (at.y - m_last.y) / m_zoom);
            camera();
        }
        m_last = at;
    }

    void remember() {
        M.undo.push_back(M.macro);
        M.redo.clear();
    }

    void resim() {
        M.probeText.clear();
        m_scrub = -1;
        saveMacro(m_pl);
        startSim(m_pl);
        redraw();
    }

    // один клик = одна точка ровно там, куда нажал по горизонтали
    void addPoint(CCPoint screen) {
        if (shown().empty()) return;
        int tick = tickForX(toWorld(screen).x);
        auto& t = M.macro.t[m_player];
        while (std::find(t.begin(), t.end(), tick) != t.end()) tick++;
        remember();
        t.push_back(tick);
        std::sort(t.begin(), t.end());
        m_sel = static_cast<int>(std::find(t.begin(), t.end(), tick) - t.begin());
        resim();
    }

    void ccTouchEnded(CCTouch* touch, CCEvent*) override {
        if (M.probe >= 0) return;
        if (m_drag >= 0) {
            int i = m_drag;
            m_drag = -1;
            if (!m_moved || M.macro.t[m_player][i] == m_from) return redraw();
            int to = M.macro.t[m_player][i];
            M.macro.t[m_player][i] = m_from;
            remember();                              // чтобы Undo вернул старое место
            M.macro.t[m_player][i] = to;
            return resim();
        }
        if (!m_moved) addPoint(touch->getLocation());
    }

    void onButton(CCObject* sender) {
        int id = static_cast<CCNode*>(sender)->getTag();
        if (id == 9) return leave(false);
        if (id == 7 || id == 8) { m_zoom = std::clamp(m_zoom * (id == 8 ? 1.3f : 0.77f), 0.25f, 5.f); return redraw(); }
        if (id == 5) { m_boxes->setVisible(!m_boxes->isVisible()); return redraw(); }
        if (M.probe >= 0) return;
        auto& t = M.macro.t[m_player];
        bool valid = m_sel >= 0 && m_sel < static_cast<int>(t.size());
        if (id == 0) return leave(true);
        if ((id == 1 && !M.undo.empty()) || (id == 2 && !M.redo.empty())) {
            auto& from = id == 1 ? M.undo : M.redo;
            auto& to = id == 1 ? M.redo : M.undo;
            to.push_back(M.macro);
            M.macro = from.back();
            from.pop_back();
            m_sel = -1;
            return resim();
        }
        if (id == 3 && valid) {                     // убираем нажатие вместе с отпусканием
            remember();
            int first = m_sel - m_sel % 2;
            t.erase(t.begin() + first, t.begin() + std::min<int>(first + 2, t.size()));
            m_sel = -1;
            return resim();
        }
        if (id == 4 && valid) {
            M.probeBase = M.macro;
            M.probeAt = m_sel;
            M.probePlayer = m_player;
            M.probe = M.probeOk = M.probeRun = 0;
            probeApply();
            startSim(m_pl);
        }
        if (id == 6 && M.died) m_cam = M.deathPos;
        if (id == 10) { m_player = 1 - m_player; m_sel = -1; }
        redraw();
    }

    void leave(bool play) {
        if (M.probe >= 0) { M.macro = M.probeBase; M.probe = -1; }
        saveMacro(m_pl);
        M.editing = M.simulating = false;
        M.ui = nullptr;
        M.movers.clear();
        auto pl = m_pl;
        bool toEditor = !play && M.fromEditor;
        this->removeFromParentAndCleanup(true);
        if (toEditor) {
            FMODAudioEngine::sharedEngine()->stopAllMusic(false);
            CCDirector::get()->replaceScene(LevelEditorLayer::scene(pl->m_level, false));
            return;
        }
        M.died = M.won = false;       // из-за этого Play раньше иногда не нажимал
        M.playing = play;
        PlatformToolbox::hideCursor();
        pl->resetLevelFromStart();
    }

    void keyBackClicked() override { leave(false); }
};

static void openStudio(PlayLayer* pl) {
    loadMacro(pl);
    M.playing = false;
    M.editing = M.used = true;
    M.probe = -1;
    FMODAudioEngine::sharedEngine()->stopAllMusic(false);
    pl->resetLevelFromStart();
    M.ui = Studio::create(pl);
    CCDirector::get()->getRunningScene()->addChild(M.ui, 1000);
    PlatformToolbox::showCursor();
    M.ui->m_cam = pl->m_player1->getPosition() + ccp(150, 60);
    startSim(pl);
    M.ui->redraw();
}

class $modify(StudioGame, GJBaseGameLayer) {
    void update(float dt) {
        if (M.openIn > 0 && isPlay(this)) {
            GJBaseGameLayer::update(dt);
            if (tickOf(this) > 2) {                      // ждём настоящего старта уровня
                M.openIn = 0;
                openStudio(PlayLayer::get());
            }
            return;
        }
        if (!M.editing || M.stepping || !isPlay(this)) return GJBaseGameLayer::update(dt);
        if (!M.simulating) return;                       // в редакторе игра стоит

        auto pl = PlayLayer::get();
        auto start = std::chrono::steady_clock::now();
        M.stepping = true;
        int stuck = 0;                                   // вызовов подряд без нового тика
        while (std::chrono::steady_clock::now() - start < std::chrono::milliseconds(40)) {
            int before = tickOf(this);
            GJBaseGameLayer::update(1.f / 240.f);
            if (tickOf(this) != before) {
                stuck = 0;
                M.idle = 0;
            } else if (++stuck >= 8 && !M.died && !M.won) {
                // после перезапуска уровню нужно несколько настоящих кадров на старт
                if (++M.idle > 600) {
                    M.simulating = false;
                    if (M.probe >= 0) M.macro = M.probeBase;
                    M.probe = -1;
                    M.probeText = fmt::format("game did not start (tick {}): Exit and open again", before);
                }
                break;
            }
            if (!(M.died || M.won || pl->m_levelEndAnimationStarted || tickOf(pl) > 100000)) continue;
            if (pl->m_levelEndAnimationStarted) M.won = true;
            M.simulating = false;
            if (M.probe >= 0) {
                bool alive = !M.died || M.deathTick >= M.probeBase.t[M.probePlayer][M.probeAt] + 200;
                M.probeRun = alive ? M.probeRun + 1 : 0;
                M.probeOk = std::max(M.probeOk, M.probeRun);
                if (++M.probe < 25) probeApply();
                else {
                    M.macro = M.probeBase;
                    M.probe = -1;
                    M.probeText = M.probeOk ? fmt::format("window: {} ticks = {:.1f} ms", M.probeOk, M.probeOk * 1000.f / 240.f)
                                            : std::string("window: NONE (impossible)");
                }
                startSim(pl);
                // после проверки нужен ещё один обычный прогон, он идёт следующим кадром
            } else {
                pl->resetLevelFromStart();
            }
            break;
        }
        M.stepping = false;
        if (M.ui && !M.simulating) M.ui->redraw();
    }

    void processCommands(float dt, bool isHalfTick, bool isLastTick) {
        GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);
        if (!(M.simulating || M.playing) || M.died || !isPlay(this)) return;

        auto pl = PlayLayer::get();
        int tick = tickOf(this);
        bool two = pl->m_level->m_twoPlayerMode;
        int mask = heldAt(0, tick) | (two && heldAt(1, tick) ? 2 : 0);

        if (M.simulating) {
            PlayerObject* a = pl->m_player1;
            PlayerObject* b = pl->m_player2;
            if (tick >= static_cast<int>(M.path.size())) {
                auto flies = [](PlayerObject* p) { return p->m_isDart || p->m_isShip || p->m_isSwing; };
                Sample now = {{a->getPosition(), b->getPosition()}, {a->getObjectRect(), b->getObjectRect()},
                              pl->m_gameState.m_isDualMode, {flies(a), flies(b)}};
                M.path.resize(tick + 1, now);
            }
            if (tick % 4 == 0) {
                for (auto& mover : M.movers) {
                    auto r = rectNow(mover.obj);
                    if (!r.equals(mover.keys.back().second)) mover.keys.push_back({tick, r});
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

class $modify(StudioPlay, PlayLayer) {
    bool init(GJGameLevel* level, bool dontCreateObjects) {
        M.editing = M.simulating = M.playing = M.used = false;
        M.ui = nullptr;
        return PlayLayer::init(level, dontCreateObjects);
    }

    void resetLevel() {
        if (M.used) {                       // отменяем отложенный экран завершения
            m_player1->stopAllActions();
            m_player2->stopAllActions();
        }
        PlayLayer::resetLevel();
        M.held = 0;
        if (M.used) m_isTestMode = true;    // прохождение не засчитывается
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
                M.killer = object;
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
        if (M.used && this->getCurrentPercent() < 90.f) return;    // хвост от расчёта
        M.playing = false;
        PlayLayer::levelComplete();
    }

    void onQuit() {
        M.editing = M.simulating = M.playing = false;
        M.ui = nullptr;
        M.movers.clear();
        PlayLayer::onQuit();
    }
};

class $modify(StudioButton, EditorUI) {
    bool init(LevelEditorLayer* editor) {
        if (!EditorUI::init(editor)) return false;
        auto size = CCDirector::get()->getWinSize();
        auto menu = CCMenu::create();
        menu->setPosition({size.width / 2, size.height - 50});
        auto sprite = ButtonSprite::create("MACRO STUDIO", "goldFont.fnt", "GJ_button_01.png", 0.7f);
        sprite->setScale(0.55f);
        menu->addChild(CCMenuItemSpriteExtra::create(sprite, this, menu_selector(StudioButton::onStudio)));
        this->addChild(menu, 100);
        return true;
    }

    void onStudio(CCObject*) {
        auto editor = LevelEditorLayer::get();
        if (!editor) return;
        EditorPauseLayer::create(editor)->saveLevel();
        M.fromEditor = true;
        M.openIn = 1;
        CCDirector::get()->replaceScene(PlayLayer::scene(editor->m_level, false));
    }
};
