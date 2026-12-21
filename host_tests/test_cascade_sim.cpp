// Closed-loop simulation of cascade mode against the measured plant.
//
// The unit tests in test_control.cpp check each rule on its own. This file asks
// a different question: does the loop actually work, and does the core floor
// hold when the loop is told to do something unsafe? Both before an animal is
// ever on the plate.
//
// The plate model comes from the bench on 17 December 2026: first order with
// dead time, 11 s of dead time, 158 s time constant, 0.34 °C per percent
// cooling and 0.74 °C per percent heating. The asymmetry is real -- resistive
// heating helps when warming and fights when cooling.
//
// The core node is a guess until part D of the test plan measures it: a 30 g
// body at roughly 3470 J/(kg·K) is about 104 J/K, coupled to the plate at
// 0.1 W/K and to the room at 0.02 W/K. The numbers are labelled as estimates
// because they are, and nothing here should be read as a tuning result. What is
// being tested is the structure: that the loop converges at all, that the
// derived setpoint stays inside the envelope, and that the floor holds.
//
// Build and run: host_tests/run.sh

#include <cmath>
#include <cstdio>
#include <deque>

#include "../firmware/muse_min/src/control.h"

static int failures = 0;
static int checks = 0;

#define CHECK(cond, what)                                                   \
    do {                                                                    \
        ++checks;                                                           \
        if (!(cond)) {                                                      \
            ++failures;                                                     \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, (what));    \
        }                                                                   \
    } while (0)

using muse::Block;
using muse::Controller;
using muse::Limits;
using muse::Measurement;
using muse::Mode;
using muse::PidGains;

namespace {

constexpr float kDeadTimeS = 11.0f;
constexpr float kPlateTauS = 158.0f;
constexpr float kGainCoolPerPct = 0.34f;
constexpr float kGainHeatPerPct = 0.74f;

// Estimates, pending part D.
constexpr float kCoreHeatCapacity = 104.0f;   // J/K, about 30 g of tissue
constexpr float kPlateToCoreW = 0.1f;         // W/K
constexpr float kCoreToRoomW = 0.02f;         // W/K
constexpr float kRoomC = 21.0f;

struct Plant {
    float plate_c = 21.0f;
    float core_c = 37.0f;
    std::deque<float> pipeline;  // dead time, one entry per step

    // One second per step: slow enough to run thousands of steps instantly,
    // fast enough against a 158 s time constant.
    void step(float percent) {
        pipeline.push_back(percent);
        float applied = 0.0f;
        if (pipeline.size() > static_cast<size_t>(kDeadTimeS)) {
            applied = pipeline.front();
            pipeline.pop_front();
        }

        // Where the plate would settle at this drive, as an offset from the room.
        const float gain = applied >= 0.0f ? kGainHeatPerPct : kGainCoolPerPct;
        const float target = kRoomC + gain * applied;
        plate_c += (target - plate_c) / kPlateTauS;

        // The core follows the plate it lies on, and leaks to the room.
        const float into_core =
            kPlateToCoreW * (plate_c - core_c) + kCoreToRoomW * (kRoomC - core_c);
        core_c += into_core / kCoreHeatCapacity;
    }
};

struct Run {
    float final_core_c = 0.0f;
    float min_core_c = 1000.0f;
    float max_core_c = -1000.0f;
    float min_plate_setpoint_c = 1000.0f;
    float max_plate_setpoint_c = -1000.0f;
    float max_output_pct = 0.0f;
    int steps_floor_active = 0;
    int steps_blocked = 0;
    int settle_step = -1;
};

// Runs the real Controller against the model for `seconds`, one step a second.
Run simulate(Controller &controller, Plant &plant, int seconds, float settle_target_c,
             float settle_band_c) {
    Run run;
    uint32_t now = 0;
    for (int i = 0; i < seconds; ++i) {
        now += 1000;
        const Measurement plate{plant.plate_c, true, now};
        const Measurement core{plant.core_c, true, now};
        const float percent = controller.update(now, plate, core);
        plant.step(percent);

        if (controller.block() != Block::None) ++run.steps_blocked;
        if (controller.floorActive()) ++run.steps_floor_active;
        if (std::fabs(percent) > run.max_output_pct) run.max_output_pct = std::fabs(percent);
        if (plant.core_c < run.min_core_c) run.min_core_c = plant.core_c;
        if (plant.core_c > run.max_core_c) run.max_core_c = plant.core_c;
        const float sp = controller.plateSetpoint();
        if (sp < run.min_plate_setpoint_c) run.min_plate_setpoint_c = sp;
        if (sp > run.max_plate_setpoint_c) run.max_plate_setpoint_c = sp;

        if (run.settle_step < 0 &&
            std::fabs(plant.core_c - settle_target_c) <= settle_band_c) {
            run.settle_step = i;
        }
    }
    run.final_core_c = plant.core_c;
    return run;
}

Controller makeController(float floor_c, const Limits &base) {
    Controller controller;
    controller.reset(0);
    Limits limits = base;
    limits.rectal_min_c = floor_c;
    controller.setLimits(limits);
    // The plate loop as SIMC suggests from the measured plant; the outer loop
    // deliberately gentle, since the core node is still an estimate.
    controller.setGains(PidGains{5.0f, 0.03f, 0.0f});
    controller.setOuterGains(PidGains{2.0f, 0.006f, 0.0f});
    controller.setMode(Mode::Cascade);
    return controller;
}

Limits benchLimits() {
    Limits limits;
    limits.max_percent = 20.0f;
    limits.plate_min_c = 5.0f;
    limits.plate_max_c = 42.0f;
    limits.max_age_ms = 2000;
    return limits;
}

void test_cascade_reaches_the_core_target() {
    Plant plant;
    Controller controller = makeController(28.0f, benchLimits());
    CHECK(controller.arm(Measurement{plant.plate_c, true, 0}, 0), "armed");
    controller.setSetpoint(33.0f);

    const Run run = simulate(controller, plant, 3 * 3600, 33.0f, 0.3f);

    CHECK(run.steps_blocked == 0, "the loop never blocked during a clean run");
    CHECK(std::fabs(run.final_core_c - 33.0f) < 0.3f,
          "the core settles at the target");
    CHECK(run.settle_step > 0 && run.settle_step < 3600,
          "and gets there within the first hour");
    // The undershoot is set by the plant, not by the loop. Across the range of
    // core nodes that part D might measure -- plate coupling 0.04 to 0.6 W/K,
    // heat capacity 52 to 208 J/K -- it runs from 0.6 to 5.4 C whatever the
    // outer gains are, and raising the outer kp past about 2 makes the
    // tightly-coupled cases worse while improving the loose ones. So this
    // checks the nominal node only, and part D decides the real number.
    CHECK(run.min_core_c > 31.0f,
          "without undershooting far past the target on the way down");
    CHECK(run.min_plate_setpoint_c >= benchLimits().plate_min_c - 1e-3f,
          "the derived plate setpoint never leaves the envelope floor");
    CHECK(run.max_plate_setpoint_c <= benchLimits().plate_max_c + 1e-3f,
          "nor its ceiling");
    CHECK(run.max_output_pct <= benchLimits().max_percent + 1e-3f,
          "and the output never exceeds the authority allowed");
    CHECK(run.steps_floor_active == 0,
          "a target above the floor never engages the floor");

    std::printf("  target 33 C: settled after %d s at %.2f C, lowest %.2f C, "
                "plate setpoint %.1f to %.1f C, peak output %.1f %%\n",
                run.settle_step, static_cast<double>(run.final_core_c),
                static_cast<double>(run.min_core_c),
                static_cast<double>(run.min_plate_setpoint_c),
                static_cast<double>(run.max_plate_setpoint_c),
                static_cast<double>(run.max_output_pct));
}

// The case the floor exists for: someone asks for a core temperature below the
// floor. The loop must pull toward the target and then be held, not win.
void test_floor_holds_against_a_target_below_it() {
    Plant plant;
    const float floor_c = 30.0f;
    Controller controller = makeController(floor_c, benchLimits());
    CHECK(controller.arm(Measurement{plant.plate_c, true, 0}, 0), "armed");
    controller.setSetpoint(25.0f);  // five degrees below the floor

    const Run run = simulate(controller, plant, 3 * 3600, 25.0f, 0.3f);

    CHECK(run.steps_floor_active > 0, "the floor engaged");
    CHECK(run.steps_blocked == 0,
          "the floor clamps rather than blocking: the system keeps running");
    // The coast past the floor is the honest limit of a clamp. The floor can
    // only engage once the core is already below it, and at that moment the
    // plate is still cold and eleven seconds of dead time are in flight; with
    // the estimated coupling the plate has to come up about five degrees before
    // it can hold the core at the floor at all. So the core coasts about two
    // degrees under before recovering. Closing that gap needs a feedforward
    // term built on the plate-to-core coupling, which is what part D measures.
    // Until then the floor should be set a couple of degrees above the real
    // limit. What the clamp does guarantee is here: the machine stops asking
    // for cooling, and the core comes back up to the floor and stays.
    CHECK(run.min_core_c > floor_c - 2.5f,
          "the core coasts under the floor by less than two and a half degrees");
    CHECK(run.final_core_c > floor_c - 1.0f, "and does not sit below it at the end");
    CHECK(run.final_core_c < floor_c + 1.5f,
          "while still being held down near the floor, not allowed to drift back up");

    std::printf("  target 25 C under a 30 C floor: lowest %.2f C, ended %.2f C, "
                "floor held for %d of %d s\n",
                static_cast<double>(run.min_core_c),
                static_cast<double>(run.final_core_c),
                run.steps_floor_active, 3 * 3600);
}

// Rewarming: the same loop has to be able to bring the core back up, which is
// the direction that matters at the end of an experiment.
void test_cascade_rewarms() {
    Plant plant;
    plant.core_c = 30.0f;
    plant.plate_c = 15.0f;
    // 20 % of authority cannot rewarm to 37. With the measured heating gain of
    // 0.74 C per percent, a 20 % ceiling puts the plate's own maximum at about
    // 21 + 14.8 = 35.8 C, below the core target, so the loop saturates and
    // stalls around 33. This is a property of the hardware authority, not of the
    // controller, and it is why this run raises the limit.
    Limits rewarm = benchLimits();
    rewarm.max_percent = 40.0f;
    Controller controller = makeController(28.0f, rewarm);
    CHECK(controller.arm(Measurement{plant.plate_c, true, 0}, 0), "armed");
    controller.setSetpoint(37.0f);

    const Run run = simulate(controller, plant, 3 * 3600, 37.0f, 0.3f);

    CHECK(std::fabs(run.final_core_c - 37.0f) < 0.3f, "the core is rewarmed to the target");
    CHECK(run.max_core_c < 38.0f, "without overshooting into a fever");
    CHECK(run.max_plate_setpoint_c <= rewarm.plate_max_c + 1e-3f,
          "and the plate setpoint stays inside the envelope while doing it");

    std::printf("  rewarm to 37 C: settled after %d s at %.2f C, highest %.2f C, "
                "plate setpoint up to %.1f C\n",
                run.settle_step, static_cast<double>(run.final_core_c),
                static_cast<double>(run.max_core_c),
                static_cast<double>(run.max_plate_setpoint_c));
}

// The floor Truls will actually use. The animal's absolute core limit is 14 C,
// so the question is how far above it the floor has to sit for the coast not to
// cross it. The answer turned out to be: much less than the 30 C case suggested.
// A plate that holds a core at 14 in a 21-degree room sits at 12.6 C, below the
// core, so the plate barely has to reverse. A plate holding a core at 30 has to
// reach 35.4, a five-degree reversal through eleven seconds of dead time. Deep
// floors are far more forgiving than mild ones, which is the opposite of what
// the earlier floor test implied.
void test_the_floor_truls_set_holds_above_the_animal_limit() {
    const float animal_limit_c = 14.0f;
    float worst = 1000.0f;
    // The twelve core nodes part D might measure.
    for (float coupling : {0.04f, 0.1f, 0.3f, 0.6f}) {
        for (float capacity : {52.0f, 104.0f, 208.0f}) {
            Plant plant;
            Limits limits = benchLimits();
            limits.max_percent = 40.0f;
            Controller controller = makeController(16.0f, limits);
            CHECK(controller.arm(Measurement{plant.plate_c, true, 0}, 0), "armed");
            controller.setSetpoint(5.0f);  // ask for far below the floor

            uint32_t now = 0;
            for (int i = 0; i < 6 * 3600; ++i) {
                now += 1000;
                const float percent = controller.update(
                    now, Measurement{plant.plate_c, true, now},
                    Measurement{plant.core_c, true, now});
                plant.pipeline.push_back(percent);
                float applied = 0.0f;
                if (plant.pipeline.size() > static_cast<size_t>(kDeadTimeS)) {
                    applied = plant.pipeline.front();
                    plant.pipeline.pop_front();
                }
                const float gain = applied >= 0.0f ? kGainHeatPerPct : kGainCoolPerPct;
                plant.plate_c += (kRoomC + gain * applied - plant.plate_c) / kPlateTauS;
                plant.core_c += (coupling * (plant.plate_c - plant.core_c) +
                                 kCoreToRoomW * (kRoomC - plant.core_c)) / capacity;
                if (plant.core_c < worst) worst = plant.core_c;
            }
        }
    }
    CHECK(worst > animal_limit_c,
          "a 16 C floor keeps every modelled animal above the 14 C limit");
    CHECK(worst > animal_limit_c + 1.0f,
          "with at least a degree to spare, since the core node is still an estimate");
    std::printf("  16 C floor against twelve core nodes: coldest core %.2f C, "
                "%.2f C above the 14 C animal limit\n",
                static_cast<double>(worst), static_cast<double>(worst - animal_limit_c));
}

// A plate envelope that cannot reach the target must fail by not getting there,
// not by winding up and then lurching when the envelope is widened.
void test_envelope_bounds_what_the_loop_can_ask_for() {
    Plant plant;
    plant.plate_c = 32.0f;  // inside the narrow envelope, or arming is refused
    Limits narrow = benchLimits();
    narrow.plate_min_c = 30.0f;  // cannot cool a core below roughly 30
    Controller controller = makeController(20.0f, narrow);
    CHECK(controller.arm(Measurement{plant.plate_c, true, 0}, 0), "armed");
    controller.setSetpoint(25.0f);

    const Run run = simulate(controller, plant, 2 * 3600, 25.0f, 0.3f);
    CHECK(run.min_plate_setpoint_c >= 30.0f - 1e-3f,
          "the loop never asks for a plate below the envelope");
    // 28.5, not 30: a plate pinned at the envelope floor does not hold the core
    // there, because the animal also loses heat to the room. With the estimated
    // coupling, 0.1*(30 - T) = 0.02*(T - 21) gives T = 28.5. The envelope bounds
    // the plate, and through it the core, but not to the same number.
    CHECK(run.final_core_c > 28.0f,
          "so the core cannot reach a target the envelope forbids");
    CHECK(run.final_core_c < 29.0f,
          "and settles at the plate-and-room equilibrium, not at the envelope");

    // Now widen the envelope. A wound-up integrator would show itself here as
    // an immediate lurch to full cooling.
    Limits wide = benchLimits();
    wide.rectal_min_c = 20.0f;
    controller.setLimits(wide);
    const float before = plant.core_c;
    const Run after = simulate(controller, plant, 120, 25.0f, 0.3f);
    CHECK(before - after.min_core_c < 1.0f,
          "widening the envelope does not lurch: no stored wind-up is released");

    std::printf("  envelope floor 30 C with a 25 C target: core held at %.2f C, "
                "plate setpoint never below %.1f C\n",
                static_cast<double>(run.final_core_c),
                static_cast<double>(run.min_plate_setpoint_c));
}

}  // namespace

int main() {
    std::printf("Cascade simulation against the plant measured on 2026-12-17.\n");
    std::printf("Core node values are estimates pending part D, so these are "
                "structural checks, not tuning results.\n");
    test_cascade_reaches_the_core_target();
    test_floor_holds_against_a_target_below_it();
    test_cascade_rewarms();
    test_the_floor_truls_set_holds_above_the_animal_limit();
    test_envelope_bounds_what_the_loop_can_ask_for();

    std::printf("%d simulation checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
