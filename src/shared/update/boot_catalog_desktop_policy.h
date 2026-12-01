#pragma once
#include "boot_catalog.h"

namespace brook {
enum class BootCatalogDesktopAction { Accept, Switch, Approve };
struct BootCatalogDesktopRequest {
    BootCatalogDesktopAction action;
    uint64_t revision, running, target, runningTrial;
};
struct BootCatalogDesktopPlan {
    uint64_t revision, active, trial, acceptDate;
    bool changed, restart;
};

// Resolves an exact row from the displayed snapshot. The disk writer still
// validates the running/target payloads and checks or arms the ticket.
inline int PlanBootCatalogDesktop(const BrookBootCatalogView& view,
                                  const BootCatalogDesktopRequest& request,
                                  uint64_t now, BootCatalogDesktopPlan& plan) {
    plan = {};
    if (!view.generation || view.generation != request.revision) return -116;
    if (!BrookBootCatalogFind(&view, request.running, nullptr)) return -116;
    BrookBootCatalogEntry target{};
    if (!BrookBootCatalogFind(&view, request.target, &target)) return -2;
    plan.revision = view.generation;
    plan.active = view.active;
    plan.trial = view.trial;
    if (request.action == BootCatalogDesktopAction::Approve) {
        if (request.target != request.running || !target.verifiedOrder) return -116;
        if (!now) return -5;
        plan.acceptDate = now;
        plan.changed = true;
        return 0;
    }
    if (request.action == BootCatalogDesktopAction::Accept) {
        if (request.target != request.running || request.runningTrial != view.trial ||
            request.running != view.active || !view.trial || target.verifiedOrder) return -116;
        if (!now) return -5;
        plan.acceptDate = now;
        plan.trial = 0;
    } else {
        if (request.target == request.running && request.target == view.active) return 0;
        plan.restart = request.target != request.running;
        plan.active = request.target;
        plan.trial = target.verifiedOrder ? 0 : view.generation + 1;
    }
    if (++plan.revision == 0) return -116;
    plan.changed = true;
    return 0;
}
}
