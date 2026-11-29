/*
 * Button Swap — оверлей libtesla.
 *
 * Сканирует системные предустановки раскладки и применяет выбранную.
 *
 * ВАЖНО (FW 20.x):
 *   hidsysSetButtonConfigEnabled / SetButtonConfigEmbeddedEnabled
 *   ограничены диапазоном [11.0.0, 18.0.0) и на новых прошивках
 *   возвращают ошибку, ничего не делая. Включать кастомные раскладки
 *   нужно через hidsysSetAllCustomButtonConfigEnabled (без ограничения).
 *
 * Типы хранилища: Full, Embedded, Left, Right.
 */

#define TESLA_INIT_IMPL
#include <tesla.hpp>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

constexpr s32 kStorageSlots = 5; /* индексы 0-4 по документации libnx */

enum class PresetKind { Full, Embedded, Left, Right };

const char *kindName(PresetKind k) {
    switch (k) {
        case PresetKind::Embedded: return "embedded";
        case PresetKind::Left:     return "left";
        case PresetKind::Right:    return "right";
        default:                   return "full";
    }
}

struct Preset {
    s32 index = -1;
    PresetKind kind = PresetKind::Full;
    std::string name;
};

bool readPresetName(s32 index, PresetKind kind, std::string *nameOut) {
    HidcfgStorageName sname{};
    Result rc = -1;

    switch (kind) {
        case PresetKind::Embedded: {
            HidcfgButtonConfigEmbedded cfg{};
            rc = hidsysGetButtonConfigStorageEmbedded(index, &cfg, &sname);
            break;
        }
        case PresetKind::Left: {
            HidcfgButtonConfigLeft cfg{};
            rc = hidsysGetButtonConfigStorageLeft(index, &cfg, &sname);
            break;
        }
        case PresetKind::Right: {
            HidcfgButtonConfigRight cfg{};
            rc = hidsysGetButtonConfigStorageRight(index, &cfg, &sname);
            break;
        }
        default: {
            HidcfgButtonConfigFull cfg{};
            rc = hidsysGetButtonConfigStorageFull(index, &cfg, &sname);
            break;
        }
    }

    if (R_FAILED(rc)) {
        return false;
    }

    sname.name[sizeof(sname.name) - 1] = '\0';
    const char *p = reinterpret_cast<const char *>(sname.name);
    if (p[0] == '\0') {
        return false;
    }

    *nameOut = p;
    return true;
}

std::vector<Preset> scanPresets() {
    std::vector<Preset> result;

    const PresetKind kinds[] = {
        PresetKind::Full, PresetKind::Embedded,
        PresetKind::Left, PresetKind::Right,
    };

    for (PresetKind kind : kinds) {
        for (s32 i = 0; i < kStorageSlots; i++) {
            std::string name;
            if (readPresetName(i, kind, &name)) {
                Preset p;
                p.index = i;
                p.kind = kind;
                p.name = name;
                result.push_back(p);
            }
        }
    }

    return result;
}

/* Включить кастомные раскладки. Единственный рабочий путь на FW 18+.
   ARUID берём текущего процесса: оверлей живёт внутри игры и должен
   включать раскладку именно для неё. */
Result enableCustomConfigs(bool enable) {
    return hidsysSetAllCustomButtonConfigEnabled(appletGetAppletResourceUserId(), enable);
}

/* Собрать список ВСЕХ подключённых контроллеров.
   hidsysGetUniquePadIds перечисляет устройства независимо от npad-слотов —
   именно он работает там, где GetUniquePadsFromNpad отдаёт 0. */
std::vector<HidsysUniquePadId> listAllPads(Result *outRc) {
    std::vector<HidsysUniquePadId> pads;
    HidsysUniquePadId buf[16];
    s32 total = 0;

    Result rc = hidsysGetUniquePadIds(buf, 16, &total);
    if (outRc != nullptr) {
        *outRc = rc;
    }
    if (R_FAILED(rc) || total <= 0) {
        return pads;
    }
    if (total > 16) total = 16;

    for (s32 i = 0; i < total; i++) {
        pads.push_back(buf[i]);
    }
    return pads;
}

/* Определить тип устройства: Embedded / FullKey / Right / Left. */
HidsysUniquePadType padType(HidsysUniquePadId pad) {
    HidsysUniquePadType t = HidsysUniquePadType_FullKeyController;
    if (R_FAILED(hidsysGetUniquePadType(pad, &t))) {
        return HidsysUniquePadType_FullKeyController;
    }
    return t;
}

/* Записать предустановку в контроллер, подобрав набор под ЕГО тип.
   Правому Joy-Con нужен Right-сеттер, левому — Left, портативу — Embedded. */
bool setPresetToPad(HidsysUniquePadId pad, s32 index) {
    HidcfgStorageName sn{};

    switch (padType(pad)) {
        case HidsysUniquePadType_Embedded: {
            HidcfgButtonConfigEmbedded cfg{};
            if (R_FAILED(hidsysGetButtonConfigStorageEmbedded(index, &cfg, &sn))) {
                return false;
            }
            return R_SUCCEEDED(hidsysSetHidButtonConfigEmbedded(pad, &cfg));
        }

        case HidsysUniquePadType_RightController: {
            HidcfgButtonConfigRight cfg{};
            if (R_FAILED(hidsysGetButtonConfigStorageRight(index, &cfg, &sn))) {
                return false;
            }
            return R_SUCCEEDED(hidsysSetHidButtonConfigRight(pad, &cfg));
        }

        case HidsysUniquePadType_LeftController: {
            HidcfgButtonConfigLeft cfg{};
            if (R_FAILED(hidsysGetButtonConfigStorageLeft(index, &cfg, &sn))) {
                return false;
            }
            return R_SUCCEEDED(hidsysSetHidButtonConfigLeft(pad, &cfg));
        }

        case HidsysUniquePadType_FullKeyController:
        default: {
            HidcfgButtonConfigFull cfg{};
            if (R_FAILED(hidsysGetButtonConfigStorageFull(index, &cfg, &sn))) {
                return false;
            }
            return R_SUCCEEDED(hidsysSetHidButtonConfigFull(pad, &cfg));
        }
    }
}

/* Применить предустановку: раздать её каждому устройству по его типу.
   Предустановка берётся из того же типа хранилища, что и устройство. */
int applyPreset(const Preset &preset, Result *outEnableRc) {
    Result rcIds = -1;
    const std::vector<HidsysUniquePadId> pads = listAllPads(&rcIds);

    int applied = 0;
    for (const auto &pad : pads) {
        if (setPresetToPad(pad, preset.index)) {
            applied++;
        }
    }

    /* Включить кастомные раскладки — без этого записанный конфиг не работает. */
    *outEnableRc = enableCustomConfigs(true);
    return applied;
}

int applyDefault() {
    enableCustomConfigs(false);
    Result rc = hidsysSetAllDefaultButtonConfig();
    return R_SUCCEEDED(rc) ? 1 : 0;
}

class GuiMain final : public tsl::Gui {
public:
    GuiMain() {}

    tsl::elm::Element *createUI() override {
        m_presets = scanPresets();

        auto *frame = new tsl::elm::OverlayFrame("Button Swap", "system presets");
        auto *list = new tsl::elm::List();

        char found[64];
        std::snprintf(found, sizeof(found), "found: %d", (int)m_presets.size());
        m_status = new tsl::elm::ListItem("Presets", found);
        list->addItem(m_status);

        /* Сколько контроллеров видит HID-сервер из оверлея. */
        Result rcIds = -1;
        const std::vector<HidsysUniquePadId> pads = listAllPads(&rcIds);

        char padsText[96];
        std::snprintf(padsText, sizeof(padsText), "n=%d rc=0x%08X", (int)pads.size(), rcIds);
        list->addItem(new tsl::elm::ListItem("Pads visible", padsText));

        list->addItem(new tsl::elm::CategoryHeader("Apply preset"));

        for (const auto &preset : m_presets) {
            char desc[96];
            std::snprintf(desc, sizeof(desc), "%s, slot %d", kindName(preset.kind), preset.index);

            auto *item = new tsl::elm::ListItem(preset.name.c_str(), desc);
            const Preset p = preset;

            item->setClickListener([this, p](u64 keys) -> bool {
                if (keys & HidNpadButton_A) {
                    Result enableRc = -1;
                    const int n = applyPreset(p, &enableRc);

                    if (m_status != nullptr) {
                        char msg[96];
                        std::snprintf(msg, sizeof(msg), "pads:%d en:0x%08X", n, enableRc);
                        m_status->setValue(msg);
                    }
                    return true;
                }
                return false;
            });

            list->addItem(item);
        }

        list->addItem(new tsl::elm::CategoryHeader("Reset"));

        auto *reset = new tsl::elm::ListItem("Default layout", "A right, B down");
        reset->setClickListener([this](u64 keys) -> bool {
            if (keys & HidNpadButton_A) {
                if (m_status != nullptr) {
                    m_status->setValue(applyDefault() > 0 ? "default" : "FAILED");
                }
                return true;
            }
            return false;
        });
        list->addItem(reset);

        frame->setContent(list);
        return frame;
    }

private:
    std::vector<Preset> m_presets;
    tsl::elm::ListItem *m_status = nullptr;
};

class OverlayMain final : public tsl::Overlay {
public:
    void initServices() override { hidsysInitialize(); }
    void exitServices() override { hidsysExit(); }

    std::unique_ptr<tsl::Gui> loadInitialGui() override {
        return std::make_unique<GuiMain>();
    }
};

} // namespace

int main(int argc, char **argv) {
    return tsl::loop<OverlayMain>(argc, argv);
}
