#include <hyprland/src/plugins/PluginAPI.hpp>
#include <hyprland/src/Compositor.hpp>
#include <hyprland/src/config/ConfigValue.hpp>
#include <hyprland/src/config/shared/workspace/WorkspaceRuleManager.hpp>
#include <hyprland/src/desktop/state/FocusState.hpp>
#include <hyprland/src/desktop/state/GlobalWindowController.hpp>
#include <hyprland/src/desktop/state/WindowState.hpp>
#include <hyprland/src/event/EventBus.hpp>
#include <hyprland/src/layout/LayoutManager.hpp>
#include <hyprland/src/keybinds/Manager.hpp>
#include <hyprland/src/keybinds/Resolver.hpp>
#include <hyprland/src/render/Renderer.hpp>
#include <hyprland/src/render/Context.hpp>
#include <hyprland/src/layout/target/WindowTarget.hpp>
#include <hyprland/src/state/MonitorState.hpp>
#include <linux/input-event-codes.h>
#include <wayland-server-core.h>

#include <sstream>
#include <stdexcept>
#include <vector>

#include "geometry.hpp"

namespace {
using omasnap::Box;
using omasnap::Zone;
using Target = Layout::ITarget;

Box plain(const CBox& b) { return {b.x, b.y, b.w, b.h}; }
CBox native(Box b) { return {b.x, b.y, b.w, b.h}; }

// Floating targets describe the client surface. Snap the whole frame,
// including Omarchy's reserved titlebar and the compositor border.
CBox frame(SP<Target> target, CBox client) {
    const auto w = target->window();
    const auto reserved = w->getFullWindowReservedArea();
    return {client.pos() - reserved.topLeft,
            client.size() + reserved.topLeft + reserved.bottomRight};
}

CBox client(SP<Target> target, CBox outer) {
    const auto w = target->window();
    const auto reserved = w->getFullWindowReservedArea();
    return {outer.pos() + reserved.topLeft,
            (outer.size() - reserved.topLeft - reserved.bottomRight).clamp({1, 1}, {})};
}

struct Saved {
    WP<Target> target;
    CBox original;
};
struct Drag {
    WP<Target> target;
    CBox original;
    Vector2D pointer;
    bool moved = false;
    bool restored = false;
};

class Snap {
  public:
    std::vector<CHyprSignalListener> listeners;
    SP<IPC::Socket1::SCommand> command;
    std::vector<Keybinds::PBind> bindings;
    wl_event_source* idle = nullptr;
    std::optional<Drag> drag, drop;
    std::vector<Saved> saved;
    PHLMONITORREF previewMonitor;
    CBox previewBox;
    Zone previewZone = Zone::none;
    double edge = 24, corner = 160, gap = -1;
    bool preview = true, keepOnScreen = true;
    bool cancelled = false;
    CHyprColor accent{0.35, 0.65, 1.0, 0.22};

    ~Snap() {
        removeBindings();
        if (idle) wl_event_source_remove(idle);
        hide();
    }

    void removeBindings() {
        if (const auto& manager = Keybinds::mgr(); manager)
            for (const auto& binding : bindings)
                manager->removeBind(binding);
        bindings.clear();
    }

    void installBindings() {
        removeBindings();
        const auto& manager = Keybinds::mgr();
        if (!manager) return;
        const auto modifiers = Keybinds::modMaskFromString("CTRL ALT SHIFT");
        for (const auto& [key, zone] : {
            std::pair{"LEFT", "left"}, {"RIGHT", "right"}, {"UP", "top"}, {"DOWN", "bottom"},
            {"U", "top-left"}, {"I", "top-right"}, {"J", "bottom-left"}, {"K", "bottom-right"}, {"RETURN", "full"}
        }) {
            if (manager->findConflictingBind(xkb_keysym_from_name(key, XKB_KEYSYM_CASE_INSENSITIVE), modifiers))
                continue;
            const std::string zoneName = zone;
            auto bind = Keybinds::CBind::make(
                {"CTRL", "ALT", "SHIFT", key}, 0,
                [this, zoneName]() -> Keybinds::SBindResult {
                    const auto w = Desktop::focusState()->window();
                    if (!eligible(w ? w->windowTarget() : nullptr)) return {.passEvent = true, .success = true, .error = ""};
                    const auto result = request("omasnap snap " + zoneName);
                    return {.passEvent = false, .success = result == "ok", .error = result == "ok" ? "" : result};
                },
                Keybinds::SExtraBindArgs{.devices = {}, .metadata = {
                    .displayKey = std::string("CTRL + ALT + SHIFT + ") + key,
                    .description = std::string("Gridnet: ") + zone,
                    .handler = "omasnap:snap", .argument = zone,
                    .submap = "", .submapReset = "",
                }});
            if (!bind) continue;
            bindings.push_back(manager->addBind(std::move(*bind)));
        }
    }

    bool eligible(SP<Target> t) const {
        const auto w = t ? t->window() : nullptr;
        return validMapped(w) && !w->isHidden() && t->floating()
            && !g_pSessionLockManager->isSessionLocked()
            && w->m_ruleApplicator->m_tagKeeper.isTagged("omarchy-floating-workspace");
    }

    PHLMONITOR monitorAt(Vector2D point) const {
        for (const auto& mon : State::monitorState()->monitors())
            if (mon->logicalBox().containsPoint(point)) return mon;
        return nullptr;
    }

    void hide() {
        if (auto mon = previewMonitor.lock()) g_pHyprRenderer->damageMonitor(mon);
        previewMonitor.reset();
        previewZone = Zone::none;
    }

    CBox placement(SP<Target> target, PHLMONITOR mon, Zone zone) const {
        const auto area = plain(mon->logicalBoxMinusReserved());
        if (gap >= 0) return native(omasnap::placement(zone, area, gap));
        static auto innerValue = CConfigValue<Config::IComplexConfigValue>("general:gaps_in");
        static auto outerValue = CConfigValue<Config::IComplexConfigValue>("general:gaps_out");
        static auto floatValue = CConfigValue<Config::IComplexConfigValue>("general:float_gaps");
        const auto inner = *static_cast<Config::CCssGapData*>(innerValue.ptr());
        const auto outer = *static_cast<Config::CCssGapData*>(outerValue.ptr());
        const auto rule = Config::workspaceRuleMgr()->getWorkspaceRuleFor(target->window()->m_workspace).value_or(Config::CWorkspaceRule{});
        auto floating = rule.m_floatGaps.value_or(*static_cast<Config::CCssGapData*>(floatValue.ptr()));
        if (floating.m_top < 0 || floating.m_right < 0 || floating.m_bottom < 0 || floating.m_left < 0)
            floating = rule.m_gapsOut.value_or(outer);
        const auto gaps = [](const Config::CCssGapData& g) -> omasnap::Gaps {
            return {double(g.m_top), double(g.m_right), double(g.m_bottom), double(g.m_left)};
        };
        return native(omasnap::placement(zone, area, gaps(rule.m_gapsIn.value_or(inner)), gaps(floating)));
    }

    void show(SP<Target> target, PHLMONITOR mon, Zone zone) {
        if (!preview || zone == Zone::none || !mon) { hide(); return; }
        const auto box = placement(target, mon, zone);
        if (mon == previewMonitor.lock() && zone == previewZone && box == previewBox) return;
        hide();
        previewMonitor = mon;
        previewZone = zone;
        previewBox = box;
        g_pHyprRenderer->damageMonitor(mon);
    }

    Saved* savedFor(SP<Target> target) {
        std::erase_if(saved, [](const auto& s) { return s.target.expired(); });
        for (auto& s : saved) if (s.target.lock() == target) return &s;
        return nullptr;
    }

    void forget(SP<Target> target) {
        std::erase_if(saved, [&](const auto& s) { return s.target.expired() || s.target.lock() == target; });
    }

    void place(SP<Target> target, PHLMONITOR mon, Zone zone, CBox original) {
        if (!eligible(target) || !mon || zone == Zone::none) return;
        // Native dragging follows the window's center across outputs; snapping
        // follows the pointer. Keep its workspace on the snap destination too.
        if (target->window()->m_workspace->m_monitor != mon) {
            const auto workspace = mon->m_activeSpecialWorkspace ? mon->m_activeSpecialWorkspace : mon->m_activeWorkspace;
            if (!workspace) return;
            Desktop::globalWindowController()->moveWindowToWorkspace(target->window(), workspace);
        }
        const auto box = client(target, placement(target, mon, zone));
        if (const auto s = savedFor(target)) original = s->original;
        forget(target);
        g_layoutManager->setTargetGeom(box, target);
        target->rememberFloatingSize(target->position().size());
        Desktop::windowState()->raise(target->window());
        saved.push_back({target, original});
    }

    void schedule() {
        if (!idle)
            idle = wl_event_loop_add_idle(g_pCompositor->m_wlEventLoop, [](void* data) {
                auto& self = *static_cast<Snap*>(data);
                self.idle = nullptr;
                self.flush();
            }, this);
    }

    void motion() {
        if (cancelled) return;
        const auto& controller = g_layoutManager->dragController();
        const auto target = controller->target();
        if (controller->mode() != MBIND_MOVE || controller->draggingTiled() || !eligible(target)) {
            drag.reset();
            hide();
            if (target && controller->mode() != MBIND_MOVE) forget(target);
            return;
        }
        // This signal runs before Hyprland applies the motion. Keep the actual
        // drag target; the focused window can change before release.
        if (!drag || drag->target.lock() != target)
            drag = Drag{target, target->position(), g_pInputManager->getMouseCoordsInternal()};
        schedule();
    }

    void release(const IPointer::SButtonEvent& event) {
        if (event.button != BTN_LEFT) return;
        if (event.state == WL_POINTER_BUTTON_STATE_PRESSED) { cancelled = false; return; }
        // Titlebars may finish the controller before this listener runs.
        if (!cancelled && drag) drop = drag;
        cancelled = false;
        drag.reset();
        // Apply after native drop handling; flush() rechecks workspace scope.
        schedule();
    }

    void flush() {
        if (drop) {
            auto completed = *drop;
            drop.reset();
            hide();
            const auto t = completed.target.lock();
            if (!eligible(t)) return;
            const auto cursor = g_pInputManager->getMouseCoordsInternal();
            if (!completed.moved && (t->position().pos() - completed.original.pos()).size() < 6) return;
            const auto mon = monitorAt(cursor);
            if (!mon) return;
            const auto zone = omasnap::zoneAt({cursor.x, cursor.y}, plain(mon->logicalBox()), edge, corner);
            if (zone != Zone::none) place(t, mon, zone, completed.original);
            else if (keepOnScreen) {
                const auto before = t->position();
                const auto after = client(t, native(omasnap::keepVisible(plain(frame(t, before)), plain(mon->logicalBoxMinusReserved()))));
                if (after != before) g_layoutManager->setTargetGeom(after, t);
            }
            return;
        }

        if (!drag) { hide(); return; }
        const auto t = drag->target.lock();
        const auto& controller = g_layoutManager->dragController();
        if (!eligible(t) || controller->target() != t || controller->mode() != MBIND_MOVE) {
            drag.reset();
            hide();
            return;
        }
        const auto cursor = g_pInputManager->getMouseCoordsInternal();
        // Keybind handling clears the native threshold flag, even when its
        // configured threshold is zero and the window is already moving.
        // Actual target movement works for both titlebars and modifier binds.
        drag->moved = drag->moved || (t->position().pos() - drag->original.pos()).size() >= 6;
        if (!drag->moved) return;

        if (!drag->restored) {
            drag->restored = true;
            if (const auto s = savedFor(t)) {
                const auto original = s->original;
                // Client size increments must not discard the pre-snap size.
                // Explicit native resize drags clear the record in motion().
                const double fraction = std::clamp((drag->pointer.x - drag->original.x) / drag->original.w, 0.0, 1.0);
                const auto reserved = t->window()->getFullWindowReservedArea();
                const double offsetY = drag->pointer.y - drag->original.y;
                const double grabY = offsetY < 0 ? std::max(offsetY, -reserved.topLeft.y)
                    : std::clamp(offsetY / drag->original.h, 0.0, 1.0) * original.h;
                const CBox restored{cursor.x - fraction * original.w, cursor.y - grabY, original.w, original.h};
                g_layoutManager->setTargetGeom(restored, t);
                t->warpPositionSize();
                // Rebase native dragging using the public controller API.
                controller->dragBegin(t, MBIND_MOVE, std::nullopt, controller->exclusiveDeviceGrab());
                drag->original = original;
                forget(t);
            }
        }
        const auto mon = monitorAt(cursor);
        const auto zone = mon ? omasnap::zoneAt({cursor.x, cursor.y}, plain(mon->logicalBox()), edge, corner) : Zone::none;
        show(t, mon, zone);
    }

    void render(const Event::SRenderStageEvent& event) {
        if (event.stage != RENDER_LAST_MOMENT || !event.context || g_pSessionLockManager->isSessionLocked()) return;
        const auto mon = previewMonitor.lock();
        if (!mon || event.monitor != mon) return;
        auto box = previewBox;
        box.translate(-mon->m_position).scale(mon->m_scale).round();
        CRectPassElement::SRectData data{};
        data.box = box;
        data.color = accent;
        data.round = int(8 * mon->m_scale);
        event.context->get().m_pass.add(makeUnique<CRectPassElement>(data));
    }

    std::string request(const std::string& input) {
        std::istringstream in(input);
        std::string prefix, action;
        in >> prefix >> action;
        if (action.empty()) action = "status";
        if (action == "status")
            return std::string("{\"ready\":true,\"dragging\":") + (drag ? "true" : "false")
                + ",\"zone\":\"" + std::string(omasnap::zoneName(previewZone)) + "\"}";
        if (action == "configure") {
            double nextEdge, nextCorner, nextGap;
            int nextPreview, nextKeep;
            unsigned rgb;
            if (!(in >> nextEdge >> nextCorner >> nextGap >> nextPreview >> nextKeep >> std::hex >> rgb)
                || !std::isfinite(nextEdge) || !std::isfinite(nextCorner) || !std::isfinite(nextGap)
                || nextEdge < 4 || nextEdge > 100 || nextCorner < 16 || nextCorner > 500
                || (nextGap != -1 && nextGap < 0) || nextGap > 100 || rgb > 0xffffff
                || (nextPreview != 0 && nextPreview != 1) || (nextKeep != 0 && nextKeep != 1))
                return "error: invalid configuration";
            edge = nextEdge; corner = nextCorner; gap = nextGap;
            preview = nextPreview; keepOnScreen = nextKeep;
            accent = CHyprColor{float((rgb >> 16) & 255) / 255.f, float((rgb >> 8) & 255) / 255.f, float(rgb & 255) / 255.f, 0.22f};
            hide();
            return "ok";
        }
        const auto w = Desktop::focusState()->window();
        const auto t = w ? w->windowTarget() : nullptr;
        if (!eligible(t)) return "error: focus a window on a floating workspace first";
        if (g_layoutManager->dragController()->target()) return "error: a drag is in progress";
        if (action == "restore") {
            const auto s = savedFor(t);
            if (!s) return "error: no saved geometry for this window";
            const auto original = s->original;
            forget(t);
            g_layoutManager->setTargetGeom(original, t);
            return "ok";
        }
        if (action == "snap") {
            std::string name;
            in >> name;
            const auto zone = omasnap::parseZone(name);
            if (zone == Zone::none) return "error: unknown snap zone";
            place(t, w->m_monitor.lock(), zone, t->position());
            return "ok";
        }
        return "error: expected status, configure, snap <zone>, or restore";
    }
};

std::unique_ptr<Snap> instance;
}

APICALL EXPORT std::string PLUGIN_API_VERSION() { return HYPRLAND_API_VERSION; }

APICALL EXPORT PLUGIN_DESCRIPTION_INFO PLUGIN_INIT(HANDLE handle) {
    if (std::string(__hyprland_api_get_hash()) != __hyprland_api_get_client_hash())
        throw std::runtime_error("Gridnet: installed headers do not match the running Hyprland; rebuild after logging in again");
    instance = std::make_unique<Snap>();
    // Hyprland 0.57 binds are callbacks; the named dispatcher is optional and
    // may be refused when the compositor has no legacy dispatcher registry.
    HyprlandAPI::addDispatcherV2(handle, "omasnap:snap", [](std::string zone) -> SDispatchResult {
        const auto w = Desktop::focusState()->window();
        if (!instance->eligible(w ? w->windowTarget() : nullptr)) return {.passEvent = true, .success = true, .error = ""};
        const auto result = instance->request("omasnap snap " + zone);
        return {.success = result == "ok", .error = result == "ok" ? "" : result};
    });
    auto& events = Event::bus()->m_events;
    instance->listeners.push_back(events.config.reloaded.listen([] { instance->installBindings(); }));
    instance->listeners.push_back(events.input.mouse.move.listen([](Vector2D, Event::SCallbackInfo&) { instance->motion(); }));
    instance->listeners.push_back(events.input.mouse.button.listen([](IPointer::SButtonEvent e, Event::SCallbackInfo&) { instance->release(e); }));
    instance->listeners.push_back(events.input.keyboard.key.listen([](IKeyboard::SKeyEvent e, Event::SCallbackInfo&) {
        if (e.keycode == KEY_ESC && instance->drag) {
            instance->cancelled = true;
            instance->drag.reset(); instance->drop.reset(); instance->hide();
        }
    }));
    instance->listeners.push_back(events.window.close.listen([](PHLWINDOW w) {
        instance->forget(w->windowTarget());
        if (instance->drag && instance->drag->target.lock() == w->windowTarget()) { instance->drag.reset(); instance->hide(); }
    }));
    instance->listeners.push_back(events.render.stage.listen([](Event::SRenderStageEvent e) { instance->render(e); }));
    instance->command = HyprlandAPI::registerHyprCtlCommand(handle, IPC::Socket1::SCommand{
        .name = "omasnap", .match = IPC::Socket1::COMMAND_MATCH_PREFIX,
        .handler = [](const IPC::Socket1::SRequest& request) -> IPC::Socket1::SResponse { return instance->request(request.command); }});
    if (!instance->command) throw std::runtime_error("Gridnet: could not register IPC command");
    instance->installBindings();
    return {"omasnap-window-snap", "Omarchy Gridnet: window snapping for floating workspaces", "hudrucan", "1.0.1"};
}

APICALL EXPORT void PLUGIN_EXIT() { instance.reset(); }
