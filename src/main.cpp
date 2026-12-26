#include <Geode/Geode.hpp>
#include <Geode/modify/MenuLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/PlayerObject.hpp>
#include <Geode/binding/FMODAudioEngine.hpp>
#include <Geode/ui/Popup.hpp>
#include <Geode/ui/TextInput.hpp>
#include <Geode/ui/ScrollLayer.hpp>
#include <Geode/ui/MDTextArea.hpp>
#include <Geode/ui/Notification.hpp>
#include <Geode/utils/async.hpp>
#include <Geode/utils/cocos.hpp>
#include <Geode/utils/file.hpp>
#include <Geode/utils/general.hpp>
#include <asp/fs/std.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <numbers>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

using namespace geode::prelude;
namespace sfs = std::filesystem;

namespace {

constexpr int VARIANT_COUNT = 20;
constexpr float EXPLOSION_SIZE = 90.f;

enum class MediaKind { Image, Audio };

// ---------------------------------------------------------------- Paths

std::string toUtf8(sfs::path const& path) {
    auto u8 = path.u8string();
    return std::string(u8.begin(), u8.end());
}

sfs::path fromUtf8(std::string const& text) {
    return sfs::path(std::u8string(text.begin(), text.end()));
}

sfs::path saveDir() {
    return Mod::get()->getSaveDir().toStdPath().unwrapOr(sfs::path{});
}

sfs::path customDir() { return saveDir() / "Custom Explosion"; }
sfs::path slotsDir() { return saveDir() / "Saved Slots"; }
sfs::path slotsFile() { return saveDir() / "slots.json"; }
sfs::path slotDir(int id) { return slotsDir() / std::to_string(id); }

void ensureModFolders() {
    std::error_code ec;
    sfs::create_directories(customDir(), ec);
    if (ec) log::warn("Cannot create custom folder: {}", ec.message());
    ec.clear();
    sfs::create_directories(slotsDir(), ec);
    if (ec) log::warn("Cannot create slots folder: {}", ec.message());
}

bool isFile(sfs::path const& path) {
    std::error_code ec;
    return sfs::is_regular_file(path, ec);
}

bool hasKind(sfs::path const& path, MediaKind kind) {
    auto ext = toUtf8(path.extension());
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    if (kind == MediaKind::Image) {
        return ext == ".png" || ext == ".jpg" || ext == ".jpeg";
    }
    return ext == ".mp3" || ext == ".wav" || ext == ".ogg" || ext == ".flac";
}

std::vector<sfs::path> listMedia(sfs::path const& dir, MediaKind kind) {
    std::vector<sfs::path> result;
    std::error_code ec;
    for (sfs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        auto path = it->path();
        if (isFile(path) && hasKind(path, kind)) result.push_back(path);
    }
    return result;
}

// Newest file of the given kind, if any
std::optional<sfs::path> scanKind(MediaKind kind) {
    std::optional<sfs::path> best;
    sfs::file_time_type bestTime{};
    for (auto const& path : listMedia(customDir(), kind)) {
        std::error_code ec;
        auto time = sfs::last_write_time(path, ec);
        if (ec) continue;
        if (!best || time > bestTime) {
            best = path;
            bestTime = time;
        }
    }
    return best;
}

struct FolderScan {
    std::optional<sfs::path> image;
    std::optional<sfs::path> audio;
};

FolderScan scanCustomFolder() {
    ensureModFolders();
    return { scanKind(MediaKind::Image), scanKind(MediaKind::Audio) };
}

void forgetTexture(sfs::path const& path) {
    auto key = toUtf8(path);
    CCTextureCache::sharedTextureCache()->removeTextureForKey(key.c_str());
}

void clearMedia(MediaKind kind) {
    for (auto const& path : listMedia(customDir(), kind)) {
        if (kind == MediaKind::Image) forgetTexture(path);
        std::error_code ec;
        sfs::remove(path, ec);
        if (ec) log::warn("Cannot remove old file: {}", ec.message());
    }
}

bool copyFile(sfs::path const& from, sfs::path const& to) {
    std::error_code ec;
    sfs::copy_file(from, to, sfs::copy_options::overwrite_existing, ec);
    if (ec) log::warn("Copy failed: {}", ec.message());
    return !ec;
}

void notify(char const* text, NotificationIcon icon) {
    Notification::create(text, icon)->show();
}

// ---------------------------------------------------------------- Active state

int currentVariant() {
    auto value = Mod::get()->getSavedValue<int64_t>("variant", 1);
    return static_cast<int>(std::clamp<int64_t>(value, 1, VARIANT_COUNT));
}

bool variantForced() { return Mod::get()->getSavedValue<bool>("use-variant", false); }
bool defaultAudioForced() { return Mod::get()->getSavedValue<bool>("default-audio", false); }

void setVariant(int index) { Mod::get()->setSavedValue<int64_t>("variant", index); }
void setVariantForced(bool value) { Mod::get()->setSavedValue<bool>("use-variant", value); }
void setDefaultAudioForced(bool value) { Mod::get()->setSavedValue<bool>("default-audio", value); }

std::optional<sfs::path> activeImage(FolderScan const& scan) {
    if (variantForced()) return std::nullopt;
    return scan.image;
}

std::optional<sfs::path> activeAudio(FolderScan const& scan) {
    if (defaultAudioForced()) return std::nullopt;
    return scan.audio;
}

// ---------------------------------------------------------------- Sprites and audio

CCSprite* validSprite(CCSprite* sprite) {
    if (!sprite || sprite->isUsingFallback()) return nullptr;
    auto size = sprite->getContentSize();
    if (size.width <= 0.f || size.height <= 0.f) return nullptr;
    return sprite;
}

CCSprite* modSprite(std::string const& file) {
    auto name = Mod::get()->expandSpriteName(file);
    return validSprite(CCSprite::create(name.c_str()));
}

CCSprite* fileSprite(sfs::path const& path) {
    auto key = toUtf8(path);
    CCTextureCache::sharedTextureCache()->removeTextureForKey(key.c_str());
    return validSprite(CCSprite::create(key.c_str()));
}

void fitSprite(CCSprite* sprite, float target) {
    auto size = sprite->getContentSize();
    sprite->setScale(target / std::max(size.width, size.height));
}

// Copies audio to a name that changes with its content, so FMOD never plays a stale cache
std::string cacheSafeAudio(sfs::path const& source) {
    std::error_code ec;
    auto size = sfs::file_size(source, ec);
    if (ec) return toUtf8(source);
    auto time = sfs::last_write_time(source, ec);
    if (ec) return toUtf8(source);

    auto dir = saveDir() / "Audio Cache";
    sfs::create_directories(dir, ec);
    if (ec) return toUtf8(source);

    auto name = fmt::format(
        "{}_{}", static_cast<unsigned long long>(size),
        static_cast<long long>(time.time_since_epoch().count())
    );
    auto target = dir / fromUtf8(name);
    target += source.extension();

    if (!isFile(target) && !copyFile(source, target)) return toUtf8(source);
    return toUtf8(target);
}

void playExplosionSound(FolderScan const& scan) {
    std::string path;
    if (auto custom = activeAudio(scan)) {
        path = cacheSafeAudio(*custom);
    }
    else {
        auto name = Mod::get()->expandSpriteName("default_boom.ogg");
        std::string full = CCFileUtils::sharedFileUtils()->fullPathForFilename(name.c_str(), false);
        // Built-in GD sound as a safety net while the mod asset is missing
        path = isFile(fromUtf8(full)) ? full : "explode_11.ogg";
    }
    FMODAudioEngine::sharedEngine()->playEffect(path);
}

// ---------------------------------------------------------------- Visual effects

void useAdditive(CCDrawNode* node) {
    ccBlendFunc blend = { GL_SRC_ALPHA, GL_ONE };
    node->setBlendFunc(blend);
}

class ShockRing : public CCNode {
protected:
    CCDrawNode* m_draw = nullptr;
    float m_time = 0.f;
    float m_delay = 0.f;
    float m_radius = 0.f;
    ccColor3B m_color{};

    bool init(float radius, float delay, ccColor3B color) {
        if (!CCNode::init()) return false;
        m_radius = radius;
        m_delay = delay;
        m_color = color;
        m_draw = CCDrawNode::create();
        useAdditive(m_draw);
        this->addChild(m_draw);
        this->scheduleUpdate();
        return true;
    }

    void update(float dt) override {
        constexpr float duration = .34f;
        m_time += dt;
        if (m_time < m_delay) return;

        float t = (m_time - m_delay) / duration;
        m_draw->clear();
        if (t >= 1.f) {
            this->unscheduleUpdate();
            this->removeFromParent();
            return;
        }

        float eased = 1.f - std::pow(1.f - t, 3.f);
        float radius = 8.f + (m_radius - 8.f) * eased;

        constexpr int segments = 40;
        CCPoint points[segments];
        for (int i = 0; i < segments; ++i) {
            float angle = 2.f * std::numbers::pi_v<float> * i / segments;
            points[i] = ccp(std::cos(angle) * radius, std::sin(angle) * radius);
        }

        ccColor4F fill = { 0.f, 0.f, 0.f, 0.f };
        ccColor4F border = {
            m_color.r / 255.f, m_color.g / 255.f, m_color.b / 255.f, .75f * (1.f - t)
        };
        m_draw->drawPolygon(points, segments, fill, 2.8f * (1.f - t) + .4f, border);
    }

public:
    static ShockRing* create(float radius, float delay, ccColor3B color) {
        auto node = new ShockRing();
        if (node->init(radius, delay, color)) {
            node->autorelease();
            return node;
        }
        delete node;
        return nullptr;
    }
};

CCDrawNode* createStar(int spikes, float outer, float inner, ccColor4F color) {
    auto node = CCDrawNode::create();
    useAdditive(node);
    ccColor4F none = { 0.f, 0.f, 0.f, 0.f };
    float step = std::numbers::pi_v<float> / spikes;
    for (int i = 0; i < spikes * 2; ++i) {
        float a = step * i;
        float b = step * (i + 1);
        float ra = i % 2 == 0 ? outer : inner;
        float rb = i % 2 == 0 ? inner : outer;
        CCPoint triangle[3] = {
            ccp(0.f, 0.f),
            ccp(std::cos(a) * ra, std::sin(a) * ra),
            ccp(std::cos(b) * rb, std::sin(b) * rb)
        };
        node->drawPolygon(triangle, 3, color, 0.f, none);
    }
    return node;
}

void popAndVanish(CCNode* node, float delay, float spin) {
    node->setScale(.2f);
    node->runAction(CCSequence::create(
        CCDelayTime::create(delay),
        CCEaseBackOut::create(CCScaleTo::create(.18f, 1.f)),
        CCEaseSineIn::create(CCScaleTo::create(.22f, 0.f)),
        CCRemoveSelf::create(),
        nullptr
    ));
    node->runAction(CCRotateBy::create(delay + .4f, spin));
}

void addSparks(CCNode* root, ccColor3B tint) {
    constexpr int count = 12;
    for (int i = 0; i < count; ++i) {
        float angle = 2.f * std::numbers::pi_v<float> * i / count + CCRANDOM_0_1() * .4f;
        float distance = 45.f + CCRANDOM_0_1() * 30.f;
        float size = 3.f + CCRANDOM_0_1() * 2.5f;

        auto spark = CCDrawNode::create();
        useAdditive(spark);
        CCPoint diamond[4] = {
            ccp(size * 2.f, 0.f), ccp(0.f, size * .6f), ccp(-size, 0.f), ccp(0.f, -size * .6f)
        };
        ccColor4F fill = { tint.r / 255.f, tint.g / 255.f, tint.b / 255.f, .9f };
        ccColor4F none = { 0.f, 0.f, 0.f, 0.f };
        spark->drawPolygon(diamond, 4, fill, 0.f, none);
        spark->setRotation(-CC_RADIANS_TO_DEGREES(angle));
        root->addChild(spark, 3);

        float duration = .32f + CCRANDOM_0_1() * .14f;
        auto offset = ccp(std::cos(angle) * distance, std::sin(angle) * distance);
        spark->runAction(CCEaseExponentialOut::create(CCMoveBy::create(duration, offset)));
        spark->runAction(CCSequence::create(
            CCEaseSineIn::create(CCScaleTo::create(duration, 0.f)),
            CCRemoveSelf::create(),
            nullptr
        ));
    }
}

void spawnExplosion(CCNode* parent, CCPoint const& position, int zOrder, FolderScan const& scan) {
    if (!parent) return;

    int variant = currentVariant();
    CCSprite* sprite = nullptr;
    if (auto image = activeImage(scan)) sprite = fileSprite(*image);
    if (!sprite) sprite = modSprite(fmt::format("mod_exp_{}.png", variant));

    auto root = CCNode::create();
    root->setPosition(position);
    parent->addChild(root, zOrder);

    // Each variant gets its own hue for rings, sparks and the fallback burst
    static ccColor3B const palette[] = {
        { 255, 170, 60 }, { 80, 200, 255 }, { 190, 110, 255 }, { 110, 255, 140 }, { 255, 90, 120 }
    };
    ccColor3B tint = palette[(variant - 1) % 5];

    if (auto ring = ShockRing::create(68.f, 0.f, tint)) root->addChild(ring, 1);
    if (auto ring = ShockRing::create(48.f, .07f, ccWHITE)) root->addChild(ring, 1);

    auto flash = createStar(12, 34.f, 24.f, { 1.f, 1.f, 1.f, .55f });
    root->addChild(flash, 0);
    popAndVanish(flash, 0.f, 20.f);

    if (sprite) {
        fitSprite(sprite, EXPLOSION_SIZE);
        float base = sprite->getScale();
        float tilt = CCRANDOM_MINUS1_1() * 10.f;
        sprite->setScale(base * .3f);
        sprite->setRotation(tilt - 8.f);
        root->addChild(sprite, 2);

        sprite->runAction(CCSequence::create(
            CCEaseBackOut::create(CCScaleTo::create(.2f, base)),
            CCEaseSineOut::create(CCScaleTo::create(.36f, base * 1.16f)),
            nullptr
        ));
        sprite->runAction(CCEaseSineOut::create(CCRotateTo::create(.56f, tilt + 6.f)));
        sprite->runAction(CCSequence::create(
            CCDelayTime::create(.28f),
            CCFadeOut::create(.28f),
            nullptr
        ));
    }
    else {
        ccColor4F outer = { tint.r / 255.f, tint.g / 255.f, tint.b / 255.f, .8f };
        auto big = createStar(10, 46.f, 22.f, outer);
        auto mid = createStar(8, 30.f, 16.f, { 1.f, .85f, .35f, .85f });
        auto core = createStar(16, 15.f, 12.f, { 1.f, 1.f, 1.f, .9f });
        root->addChild(big, 2);
        root->addChild(mid, 2);
        root->addChild(core, 2);
        popAndVanish(big, 0.f, 35.f);
        popAndVanish(mid, .03f, -45.f);
        popAndVanish(core, .05f, 25.f);
    }

    addSparks(root, tint);

    root->runAction(CCSequence::create(
        CCDelayTime::create(.8f),
        CCRemoveSelf::create(),
        nullptr
    ));
}

// ---------------------------------------------------------------- Slot storage

struct Slot {
    int id = 0;
    std::string name;
    bool useModVariant = true;
    int variantIndex = 1;
    std::string imageFile;
    std::string audioFile;
};

// Returns nullopt when slots.json exists but is unreadable, so it is never overwritten
std::optional<std::vector<Slot>> loadSlots() {
    ensureModFolders();
    std::vector<Slot> slots;
    std::error_code ec;
    if (!sfs::exists(slotsFile(), ec)) {
        if (ec) return std::nullopt;
        return slots;
    }

    std::ifstream stream(slotsFile(), std::ios::binary);
    if (!stream) return std::nullopt;
    std::string text((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());

    auto parsed = matjson::parse(text);
    if (!parsed.isOk()) return std::nullopt;
    matjson::Value root = parsed.unwrap();
    if (!root.isArray()) return std::nullopt;

    for (auto const& item : root) {
        Slot slot;
        slot.id = static_cast<int>(item["id"].asInt().unwrapOr(0));
        if (slot.id <= 0) continue;
        slot.name = item["name"].asString().unwrapOr(fmt::format("Slot {}", slot.id));
        slot.useModVariant = item["useModVariant"].asBool().unwrapOr(true);
        slot.variantIndex = std::clamp(
            static_cast<int>(item["variantIndex"].asInt().unwrapOr(1)), 1, VARIANT_COUNT
        );
        slot.imageFile = item["imageFile"].asString().unwrapOr("");
        slot.audioFile = item["audioFile"].asString().unwrapOr("");
        slots.push_back(std::move(slot));
    }
    return slots;
}

bool storeSlots(std::vector<Slot> const& slots) {
    ensureModFolders();
    matjson::Value root = matjson::Value::array();
    for (auto const& slot : slots) {
        matjson::Value item = matjson::Value::object();
        item["id"] = slot.id;
        item["name"] = slot.name;
        item["useModVariant"] = slot.useModVariant;
        item["variantIndex"] = slot.variantIndex;
        item["imageFile"] = slot.imageFile;
        item["audioFile"] = slot.audioFile;
        root.push(std::move(item));
    }

    auto temp = saveDir() / "slots.json.tmp";
    {
        std::ofstream stream(temp, std::ios::binary | std::ios::trunc);
        if (!stream) return false;
        stream << root.dump();
        stream.flush();
        if (!stream) return false;
    }
    std::error_code ec;
    sfs::rename(temp, slotsFile(), ec);
    if (ec) {
        log::warn("Cannot write slots.json: {}", ec.message());
        return false;
    }
    return true;
}

int nextSlotId(std::vector<Slot> const& slots) {
    int id = 0;
    for (auto const& slot : slots) id = std::max(id, slot.id);
    return id + 1;
}

bool saveCurrentAsSlot(std::string name) {
    ensureModFolders();
    auto slots = loadSlots();
    if (!slots) return false;

    auto scan = scanCustomFolder();
    Slot slot;
    slot.id = nextSlotId(*slots);
    slot.name = name.empty() ? fmt::format("Slot {}", slot.id) : std::move(name);
    slot.variantIndex = currentVariant();

    auto dir = slotDir(slot.id);
    std::error_code ec;
    sfs::remove_all(dir, ec);
    ec.clear();
    sfs::create_directories(dir, ec);
    if (ec) return false;

    if (auto image = activeImage(scan)) {
        if (!copyFile(*image, dir / image->filename())) return false;
        slot.useModVariant = false;
        slot.imageFile = toUtf8(image->filename());
    }
    if (auto audio = activeAudio(scan)) {
        if (!copyFile(*audio, dir / audio->filename())) return false;
        slot.audioFile = toUtf8(audio->filename());
    }

    slots->push_back(std::move(slot));
    return storeSlots(*slots);
}

bool applySlot(Slot const& slot) {
    ensureModFolders();
    auto dir = slotDir(slot.id);
    auto imageName = fromUtf8(slot.imageFile).filename();
    auto audioName = fromUtf8(slot.audioFile).filename();

    // Verify everything before touching the active folder
    if (!slot.useModVariant && (imageName.empty() || !isFile(dir / imageName))) return false;
    if (!audioName.empty() && !isFile(dir / audioName)) return false;

    clearMedia(MediaKind::Image);
    clearMedia(MediaKind::Audio);

    if (!slot.useModVariant) {
        if (!copyFile(dir / imageName, customDir() / imageName)) return false;
        forgetTexture(customDir() / imageName);
    }
    if (!audioName.empty() && !copyFile(dir / audioName, customDir() / audioName)) return false;

    setVariant(slot.variantIndex);
    setVariantForced(slot.useModVariant);
    setDefaultAudioForced(audioName.empty());
    return true;
}

// ---------------------------------------------------------------- File picker

void refreshMainPopup();

void importFile(sfs::path const& source, MediaKind kind) {
    ensureModFolders();
    if (!isFile(source) || !hasKind(source, kind)) {
        notify("Unsupported or unreadable file.", NotificationIcon::Error);
        return;
    }

    // Stage first: the picked file may already live inside the active folder
    auto name = source.filename();
    auto staged = saveDir() / "import.tmp";
    if (!copyFile(source, staged)) {
        notify("Could not copy the file.", NotificationIcon::Error);
        return;
    }

    clearMedia(kind);
    bool copied = copyFile(staged, customDir() / name);
    std::error_code ec;
    sfs::remove(staged, ec);

    if (!copied) {
        notify("Could not copy the file.", NotificationIcon::Error);
        return;
    }

    if (kind == MediaKind::Image) {
        forgetTexture(customDir() / name);
        setVariantForced(false);
        notify("Image applied!", NotificationIcon::Success);
    }
    else {
        setDefaultAudioForced(false);
        notify("Audio applied!", NotificationIcon::Success);
    }
    refreshMainPopup();
}

void pickMedia(MediaKind kind) {
    ensureModFolders();
    // Global holder outlives every popup, so closing the menu cannot leave a dangling listener
    static auto* holder = new async::TaskHolder<file::PickResult>();

    file::FilePickOptions options;
    if (kind == MediaKind::Image) {
        options.filters = { { "Image Files", { "*.png", "*.jpg", "*.jpeg" } } };
    }
    else {
        options.filters = { { "Audio Files", { "*.mp3", "*.wav", "*.ogg", "*.flac" } } };
    }

    holder->spawn(
        file::pick(file::PickMode::OpenFile, std::move(options)),
        [kind](file::PickResult result) {
            if (!result.isOk()) {
                notify("File picker failed.", NotificationIcon::Error);
                return;
            }
            auto picked = result.unwrap();
            if (!picked) return;
            auto path = picked->toStdPath().unwrapOr(sfs::path{});
            importFile(path, kind);
        }
    );
}

// ---------------------------------------------------------------- UI helpers

CCMenu* createMenu(CCSize const& size) {
    auto menu = CCMenu::create();
    menu->setPosition({ 0.f, 0.f });
    menu->setContentSize(size);
    return menu;
}

CCMenuItemSpriteExtra* addButton(
    CCMenu* menu, char const* text, CCPoint const& position, float scale,
    geode::Function<void()> action, char const* background = "GJ_button_01.png"
) {
    auto sprite = ButtonSprite::create(text, "goldFont.fnt", background, .8f);
    sprite->setScale(scale);
    auto button = CCMenuItemExt::createSpriteExtra(
        sprite,
        [action = std::move(action)](CCMenuItemSpriteExtra*) mutable { action(); }
    );
    button->setPosition(position);
    menu->addChild(button);
    return button;
}

// ---------------------------------------------------------------- Name popup

class NamePopup : public geode::Popup {
protected:
    TextInput* m_input = nullptr;
    geode::Function<void(std::string)> m_done;

    bool init(char const* title, std::string const& initial, geode::Function<void(std::string)> done) {
        if (!Popup::init(280.f, 140.f)) return false;
        m_done = std::move(done);
        this->setTitle(title);

        m_input = TextInput::create(220.f, "Enter slot name...");
        m_input->setCommonFilter(CommonFilter::Any);
        m_input->setMaxCharCount(24);
        m_input->setString(initial);
        m_input->setPosition({ 140.f, 78.f });
        m_mainLayer->addChild(m_input);

        auto menu = createMenu(m_size);
        m_mainLayer->addChild(menu);
        addButton(menu, "Confirm", { 140.f, 30.f }, .75f, [this] {
            std::string value = m_input->getString();
            auto done = std::move(m_done);
            this->onClose(nullptr);
            if (done) done(std::move(value));
        });
        return true;
    }

public:
    static NamePopup* create(
        char const* title, std::string const& initial, geode::Function<void(std::string)> done
    ) {
        auto popup = new NamePopup();
        if (popup->init(title, initial, std::move(done))) {
            popup->autorelease();
            return popup;
        }
        delete popup;
        return nullptr;
    }
};

// ---------------------------------------------------------------- Slot manager

class SlotManagerPopup : public geode::Popup {
protected:
    ScrollLayer* m_scroll = nullptr;
    CCLabelBMFont* m_empty = nullptr;

    bool init() override {
        if (!Popup::init(400.f, 260.f)) return false;
        this->setTitle("Saved Explosion Slots");

        m_scroll = ScrollLayer::create(CCSize{ 370.f, 165.f });
        m_scroll->ignoreAnchorPointForPosition(false);
        m_scroll->setAnchorPoint({ .5f, .5f });
        m_scroll->setPosition({ 200.f, 138.f });
        m_mainLayer->addChild(m_scroll);

        m_empty = CCLabelBMFont::create("No saved slots yet", "bigFont.fnt");
        m_empty->setScale(.45f);
        m_empty->setPosition({ 200.f, 138.f });
        m_mainLayer->addChild(m_empty);

        auto menu = createMenu(m_size);
        m_mainLayer->addChild(menu);
        addButton(menu, "+ Save Slot", { 200.f, 30.f }, .7f, [this] { this->promptSave(); });

        this->rebuild();
        return true;
    }

    // Deferred so a row is never destroyed while its own button is running
    void rebuildLater() {
        queueInMainThread([self = Ref<SlotManagerPopup>(this)] {
            if (self->getParent()) self->rebuild();
        });
    }

    void rebuild() {
        auto content = m_scroll->m_contentLayer;
        content->removeAllChildren();

        auto slots = loadSlots();
        m_empty->setString(slots ? "No saved slots yet" : "slots.json is unreadable");
        m_empty->setVisible(!slots || slots->empty());
        if (!slots) return;

        constexpr float rowHeight = 44.f;
        float height = std::max(165.f, rowHeight * slots->size());
        content->setContentSize({ 370.f, height });

        float y = height - rowHeight;
        for (auto const& slot : *slots) {
            this->addRow(content, slot, y);
            y -= rowHeight;
        }
        content->setPositionY(165.f - height);
    }

    void addRow(CCNode* content, Slot const& slot, float y) {
        auto back = CCLayerColor::create({ 0, 0, 0, 80 }, 366.f, 40.f);
        back->setPosition({ 2.f, y + 2.f });
        content->addChild(back);

        auto contents = slot.useModVariant
            ? fmt::format("Mod Variant #{}", slot.variantIndex)
            : slot.imageFile;
        auto title = fmt::format("{} - {}", slot.name, contents);

        auto name = CCLabelBMFont::create(title.c_str(), "bigFont.fnt");
        name->setAnchorPoint({ 0.f, .5f });
        name->limitLabelWidth(170.f, .4f, .1f);
        name->setPosition({ 8.f, 27.f });
        back->addChild(name);

        auto sound = slot.audioFile.empty()
            ? std::string("Sound: Default")
            : fmt::format("Sound: {}", slot.audioFile);
        auto info = CCLabelBMFont::create(sound.c_str(), "chatFont.fnt");
        info->setAnchorPoint({ 0.f, .5f });
        info->limitLabelWidth(170.f, .55f, .1f);
        info->setColor({ 180, 220, 255 });
        info->setPosition({ 8.f, 11.f });
        back->addChild(info);

        auto menu = createMenu({ 366.f, 40.f });
        back->addChild(menu);

        addButton(menu, "Load", { 210.f, 20.f }, .5f, [slot] {
            if (applySlot(slot)) {
                refreshMainPopup();
                notify("Slot loaded!", NotificationIcon::Success);
            }
            else {
                notify("Slot files are missing or unreadable.", NotificationIcon::Error);
            }
        });
        addButton(menu, "Rename", { 268.f, 20.f }, .5f, [this, id = slot.id, current = slot.name] {
            this->promptRename(id, current);
        }, "GJ_button_02.png");
        addButton(menu, "Delete", { 333.f, 20.f }, .5f, [this, id = slot.id] {
            this->confirmDelete(id);
        }, "GJ_button_06.png");
    }

    void promptSave() {
        auto slots = loadSlots();
        if (!slots) {
            notify("slots.json is unreadable.", NotificationIcon::Error);
            return;
        }
        auto initial = fmt::format("Slot {}", nextSlotId(*slots));
        auto popup = NamePopup::create(
            "Save Slot", initial,
            [self = Ref<SlotManagerPopup>(this)](std::string name) {
                if (saveCurrentAsSlot(std::move(name))) {
                    notify("Slot saved!", NotificationIcon::Success);
                    self->rebuildLater();
                }
                else {
                    notify("Could not save the slot.", NotificationIcon::Error);
                }
            }
        );
        if (popup) popup->show();
    }

    void promptRename(int id, std::string const& current) {
        auto popup = NamePopup::create(
            "Rename Slot", current,
            [self = Ref<SlotManagerPopup>(this), id](std::string name) {
                if (name.empty()) return;
                auto slots = loadSlots();
                if (!slots) return;
                for (auto& slot : *slots) {
                    if (slot.id == id) slot.name = name;
                }
                if (storeSlots(*slots)) self->rebuildLater();
                else notify("Could not rename the slot.", NotificationIcon::Error);
            }
        );
        if (popup) popup->show();
    }

    void confirmDelete(int id) {
        ensureModFolders();
        createQuickPopup(
            "Delete Slot",
            "Are you sure you want to delete this slot?",
            "Cancel", "Delete",
            [self = Ref<SlotManagerPopup>(this), id](FLAlertLayer*, bool confirmed) {
                if (!confirmed) return;
                auto slots = loadSlots();
                if (!slots) return;
                std::erase_if(*slots, [id](Slot const& slot) { return slot.id == id; });
                if (!storeSlots(*slots)) {
                    notify("Could not delete the slot.", NotificationIcon::Error);
                    return;
                }
                std::error_code ec;
                sfs::remove_all(slotDir(id), ec);
                if (ec) log::warn("Cannot remove slot folder: {}", ec.message());
                self->rebuildLater();
            }
        );
    }

public:
    static SlotManagerPopup* create() {
        auto popup = new SlotManagerPopup();
        if (popup->init()) {
            popup->autorelease();
            return popup;
        }
        delete popup;
        return nullptr;
    }
};

// ---------------------------------------------------------------- Guide popup

class GuidePopup : public geode::Popup {
protected:
    bool init() override {
        if (!Popup::init(390.f, 260.f)) return false;
        this->setTitle("How To Use");

        std::string guide =
            "## Variants\n"
            "Use the <cy>arrow buttons</c> to pick one of <cg>20 built-in variants</c>.\n\n"
            "## File Picker\n"
            "- <cg>Select Image</c>: PNG, JPG, JPEG\n"
            "- <cg>Select Audio</c>: MP3, WAV, OGG, FLAC\n\n"
            "## Manual Folder\n"
            "- <cg>Open Folder</c> or <cg>Copy Path</c>\n"
            "- Add your files to <cb>Custom Explosion</c>\n"
            "- Press <cg>Scan / Refresh</c>\n\n"
            "## Slots\n"
            "Open <cb>Slot Manager</c> to save, load, rename or delete setups. "
            "<cr>Loading a slot replaces the files in the custom folder.</c>\n\n"
            "## Reset\n"
            "<cg>Reset Default</c> restores Variant #1 and the default sound without deleting files.";

        auto area = MDTextArea::create(guide, CCSize{ 355.f, 200.f });
        area->ignoreAnchorPointForPosition(false);
        area->setAnchorPoint({ .5f, .5f });
        area->setPosition({ 195.f, 115.f });
        m_mainLayer->addChild(area);
        return true;
    }

public:
    static GuidePopup* create() {
        auto popup = new GuidePopup();
        if (popup->init()) {
            popup->autorelease();
            return popup;
        }
        delete popup;
        return nullptr;
    }
};

// ---------------------------------------------------------------- Main popup

class MainExplosionPopup : public geode::Popup {
protected:
    static inline MainExplosionPopup* s_instance = nullptr;
    CCLabelBMFont* m_status = nullptr;
    CCLabelBMFont* m_sound = nullptr;
    CCLabelBMFont* m_variant = nullptr;

    bool init() override {
        if (!Popup::init(420.f, 280.f)) return false;
        s_instance = this;
        this->setTitle("Custom Death Explosion");

        m_status = CCLabelBMFont::create("", "bigFont.fnt");
        m_status->setPosition({ 210.f, 236.f });
        m_mainLayer->addChild(m_status);

        m_sound = CCLabelBMFont::create("", "chatFont.fnt");
        m_sound->setPosition({ 210.f, 219.f });
        m_mainLayer->addChild(m_sound);

        m_variant = CCLabelBMFont::create("", "goldFont.fnt");
        m_variant->setPosition({ 210.f, 188.f });
        m_mainLayer->addChild(m_variant);

        auto menu = createMenu(m_size);
        m_mainLayer->addChild(menu);

        for (int direction : { -1, 1 }) {
            auto arrow = CCSprite::createWithSpriteFrameName("GJ_arrow_01_001.png");
            arrow->setScale(.6f);
            arrow->setFlipX(direction > 0);
            auto button = CCMenuItemExt::createSpriteExtra(
                arrow,
                [this, direction](CCMenuItemSpriteExtra*) {
                    int next = (currentVariant() - 1 + direction + VARIANT_COUNT) % VARIANT_COUNT + 1;
                    setVariant(next);
                    setVariantForced(true);
                    this->refresh();
                }
            );
            button->setPosition({ 210.f + direction * 105.f, 188.f });
            menu->addChild(button);
        }

        addButton(menu, "Select Image", { 135.f, 146.f }, .65f, [] { pickMedia(MediaKind::Image); });
        addButton(menu, "Select Audio", { 285.f, 146.f }, .65f, [] { pickMedia(MediaKind::Audio); });

        addButton(menu, "Open Folder", { 135.f, 113.f }, .65f, [] {
            ensureModFolders();
            if (!file::openFolder(asp::fs::Path::fromStdPath(customDir()).view())) {
                notify("Cannot open folder here. Use Copy Path.", NotificationIcon::Warning);
            }
        }, "GJ_button_02.png");
        addButton(menu, "Copy Path", { 285.f, 113.f }, .65f, [] {
            ensureModFolders();
            auto path = toUtf8(customDir());
            if (geode::utils::clipboard::write(path)) {
                notify("Path copied!", NotificationIcon::Info);
            }
            else {
                notify("Could not copy the path.", NotificationIcon::Error);
            }
        }, "GJ_button_02.png");

        addButton(menu, "Scan / Refresh", { 80.f, 79.f }, .55f, [this] {
            setVariantForced(false);
            setDefaultAudioForced(false);
            this->refresh();
            notify("Folder scanned!", NotificationIcon::Info);
        }, "GJ_button_04.png");
        addButton(menu, "Slot Manager", { 210.f, 79.f }, .55f, [] {
            if (auto popup = SlotManagerPopup::create()) popup->show();
        }, "GJ_button_04.png");
        addButton(menu, "Reset Default", { 340.f, 79.f }, .55f, [this] {
            setVariant(1);
            setVariantForced(true);
            setDefaultAudioForced(true);
            this->refresh();
            notify("Restored defaults.", NotificationIcon::Success);
        }, "GJ_button_06.png");

        addButton(menu, "TEST EXPLOSION", { 210.f, 35.f }, .8f, [this] {
            auto scan = scanCustomFolder();
            this->refresh();
            spawnExplosion(m_mainLayer, { 210.f, 145.f }, 100, scan);
            playExplosionSound(scan);
        });

        auto infoSprite = CCSprite::createWithSpriteFrameName("GJ_infoIcon_001.png");
        auto infoButton = CCMenuItemExt::createSpriteExtra(
            infoSprite,
            [](CCMenuItemSpriteExtra*) {
                if (auto popup = GuidePopup::create()) popup->show();
            }
        );
        infoButton->setPosition({ 400.f, 260.f });
        menu->addChild(infoButton);

        this->refresh();
        return true;
    }

public:
    ~MainExplosionPopup() override {
        if (s_instance == this) s_instance = nullptr;
    }

    static MainExplosionPopup* instance() { return s_instance; }

    void refresh() {
        auto scan = scanCustomFolder();

        std::string status;
        if (auto image = activeImage(scan)) {
            status = fmt::format("Active: Custom ({})", toUtf8(image->filename()));
        }
        else {
            status = fmt::format("Active: Mod Variant #{}", currentVariant());
        }
        m_status->setString(status.c_str());
        m_status->limitLabelWidth(370.f, .45f, .1f);

        std::string sound = "Sound: Default";
        if (auto audio = activeAudio(scan)) {
            sound = fmt::format("Sound: {}", toUtf8(audio->filename()));
        }
        m_sound->setString(sound.c_str());
        m_sound->limitLabelWidth(370.f, .65f, .1f);

        auto variant = fmt::format("Variant {} / {}", currentVariant(), VARIANT_COUNT);
        m_variant->setString(variant.c_str());
        m_variant->setScale(.65f);
    }

    static MainExplosionPopup* create() {
        auto popup = new MainExplosionPopup();
        if (popup->init()) {
            popup->autorelease();
            return popup;
        }
        delete popup;
        return nullptr;
    }
};

void refreshMainPopup() {
    if (auto popup = MainExplosionPopup::instance()) popup->refresh();
}

// ---------------------------------------------------------------- Gameplay state

bool s_exploded = false;
bool s_hidPlayer1 = false;
bool s_hidPlayer2 = false;

bool isMainPlayer(PlayerObject* player) {
    auto playLayer = PlayLayer::get();
    return playLayer && (player == playLayer->m_player1 || player == playLayer->m_player2);
}

} // namespace

$on_mod(Loaded) {
    ensureModFolders();
}

// ---------------------------------------------------------------- Hooks

class $modify(ExplosionMenuLayer, MenuLayer) {
    bool init() {
        if (!MenuLayer::init()) return false;

        auto menu = this->getChildByID("bottom-menu");
        if (!menu) return true;

        CCSprite* icon = modSprite("btn_icon.png");
        if (!icon) icon = CCSprite::createWithSpriteFrameName("GJ_optionsBtn02_001.png");
        if (!icon) return true;
        fitSprite(icon, 46.f);

        // Fixed-size holder keeps the layout consistent for any source resolution
        auto holder = CCNode::create();
        holder->setContentSize({ 48.f, 48.f });
        holder->setAnchorPoint({ .5f, .5f });
        icon->setPosition({ 24.f, 24.f });
        holder->addChild(icon);

        auto button = CCMenuItemExt::createSpriteExtra(
            holder,
            [](CCMenuItemSpriteExtra*) {
                if (auto popup = MainExplosionPopup::create()) popup->show();
            }
        );
        button->setID("explosion-button"_spr);
        menu->addChild(button);
        menu->updateLayout();
        return true;
    }
};

class $modify(ExplosionPlayerObject, PlayerObject) {
    // Suppresses the vanilla explosion so only the custom one is visible
    void playDeathEffect() {
        if (isMainPlayer(this)) return;
        PlayerObject::playDeathEffect();
    }

    void playerDestroyed(bool p0) {
        PlayerObject::playerDestroyed(p0);

        auto pl = PlayLayer::get();
        if (!pl) return;
        if (!(this == pl->m_player1 || this == pl->m_player2)) return;
        if (p0) return;

        this->setVisible(false);
        if (this == pl->m_player1) s_hidPlayer1 = true;
        else s_hidPlayer2 = true;

        if (s_exploded) return;
        s_exploded = true;

        CCNode* parent = this->getParent();
        CCPoint position = this->getPosition();
        // A batch node only accepts sprites sharing its texture, so climb above it
        while (parent && typeinfo_cast<CCSpriteBatchNode*>(parent)) {
            auto world = parent->convertToWorldSpace(position);
            parent = parent->getParent();
            if (parent) position = parent->convertToNodeSpace(world);
        }
        if (!parent) return;

        auto scan = scanCustomFolder();
        spawnExplosion(parent, position, 1000, scan);
        playExplosionSound(scan);
    }
};

class $modify(ExplosionPlayLayer, PlayLayer) {
    void resetLevel() {
        PlayLayer::resetLevel();
        s_exploded = false;
        if (s_hidPlayer1 && m_player1) m_player1->setVisible(true);
        if (s_hidPlayer2 && m_player2) m_player2->setVisible(true);
        s_hidPlayer1 = false;
        s_hidPlayer2 = false;
    }
};
