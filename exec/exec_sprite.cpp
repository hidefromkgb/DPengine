#include <algorithm>
#include <cassert>
#include <cstdio>

#include "exec_library.hpp"
#include "exec_prng.h"
#include "exec_sprite.hpp"



static bool is_pressed(int8_t code, uint64_t kchr, uint64_t kcmd) {
    if ((code < KEY_CHR_NONE) || (code > KEY_CMD_ALL)) return false;
    const uint64_t keys = (code >= KEY_CMD_NONE) ? kcmd : kchr;
    if (code >= KEY_CMD_NONE) code -= KEY_CMD_NONE;
    return !!(keys & ((uint64_t)1 << code));
}

static int bound_crossed(float move, float offs, int32_t bmin, int32_t bmax) {
    if ((move < 0.f) && (offs + move <= bmin)) return -1;
    if ((move > 0.f) && (offs + move >= bmax)) return  1;
    return 0;
}

const effect_t *sprite_t::fx() const {
    return static_cast<const effect_t*>(unit_);
}

void sprite_t::advance(int64_t time, bool reset) {
    if (reset) curr_frame_ = UINT32_MAX;
    assert(unit_);
    if (auto uuid = unit_->advance(
            get_flag(left), time, next_frame_time_, curr_frame_))
        uuid_ = uuid;
}

// the participant of TKT whose library is LIB; few participants, scan is fine
// TODO: switch to dictionary_t lookup once it lands
sprite_t *sprite_t::in_interaction(
        const interaction_ticket_t &tkt, lib_id_t lib) {
    if (tkt.initiator && tkt.initiator->lib_->id() == lib)
        return tkt.initiator;
    for (size_t i = 0; i < tkt.ntargets; i++)
        if (tkt.targets[i]->lib_->id() == lib) return tkt.targets[i];
    return nullptr;
}

void sprite_t::terminate_interaction(
        uint32_t *seed, int64_t time, bool force_clear) {
    auto drop_interacting = [](sprite_t &here, bool force_clear) {
        const bool is_special = here.get_flag(special);
        if (force_clear) *((is_special) ? &here.resume_ : &here.bhv_) = nullptr;
        if (!is_special) here.next_bhv_time_ = 0;
        here.set_flag(interacting, false);
    };
    drop_interacting(*tkt_->initiator, force_clear);
    for (size_t iter = 0; iter < tkt_->ntargets; iter++)
        drop_interacting(*tkt_->targets[iter], force_clear);
    tkt_->due = time + tkt_->def->duration().u
              + RNG_LoadBounded(seed, tkt_->def->duration().v);
}

bool sprite_t::next_behaviour(
        uint32_t *seed, int64_t time, T2IV area, const cast_t &cast) {
    if (get_flag(special) || (time < next_bhv_time_)) return false;
    const auto next = lib_->next_behaviour(seed, bhv_);
    assert(next);
    printf("[DBG] NEXT_BHV %s linked=%d interacting=%d\n",
            lib_->name().str, (int)next->linked_id(),
            (int)get_flag(interacting));
    if (get_flag(interacting) && !(bhv_ && bhv_->linked_id()))
        terminate_interaction(seed, time, false);
    if (!next->follow_target()) {
        parent_ = nullptr;
    } else if (get_flag(interacting)) {
        // follow a participant only, so a linked chain forms, not a pile-up
        parent_ = in_interaction(*tkt_, next->follow_target());
    } else {
        const auto target = pick_target(seed, *next, cast);
        // nobody to follow, keeping the current behaviour for another update:
        // unlike links or the very first pick, random ones can be redone later
        if (!target && bhv_ && !bhv_->linked_id()) return false;
        parent_ = target;
    }
    apply_behaviour(seed, area, *next);
    next_bhv_time_ = time + bhv_->choose_duration(seed);
    return true;
}

void sprite_t::apply_behaviour(
        uint32_t *seed, T2IV area, const behaviour_t &next) {
    const auto prev_unit = unit_;
    const bool prev_left = get_flag(left);
    bhv_ = &next;
    unit_ = (has_target()) ? &lib_->follow_override(seed, next, false) : &next;
    set_flag(enroute, false);
    set_flag(wanteffects, true); // see sprite_bank_t::deploy_effects()
    // controlled sprites get their velocity from sprite_bank_t::update()
    velocity_ = (get_flag(special)) ? T2FV{} : bhv_->choose_velocity(seed);
    // a moving sprite faces where it goes, a static one keeps its current
    // side unless it has none yet - either way the side has to be settled
    // before the center is looked up, as the two sides differ
    if (velocity_.x || !prev_unit)
        set_flag(left, (velocity_.x) ? velocity_.x < 0.f
                                     : RNG_LoadBounded(seed, 2));
    const auto center = unit_->center(get_flag(left));
    if (prev_unit) { // sprite already on screen: aligning the new center
        const auto prev_center = prev_unit->center(prev_left);
        position_.x += prev_center.x - center.x;
        position_.y -= prev_center.y - center.y;
    } else if (unit_->dims(get_flag(left)).x) { // first anim: placing sprite
        auto x = area.x - 2 * center.x;
        x = (x <= 1) ? x >> 1 : (decltype(x))RNG_LoadBounded(seed, x);
        auto y = area.y - 2 * center.y;
        y = (y <= 1) ? y : (decltype(y))RNG_LoadBounded(seed, y);
        position_ = {{decltype(position_.x)(x),
                      decltype(position_.y)(y) + 2 * center.y}};
    }
}

const behaviour_t &sprite_t::base_bhv() const {
    return *((get_flag(special)) ? resume_ : bhv_);
}

void sprite_t::pick_special(uint32_t *seed, T2IV area, flags_t state,
        const behaviour_t &special_bhv) {
    assert(state && ((special & state) == state));
    const bool was_special = get_flag(special);
    if (set_flag(state, true)) return; // STATE was set already, exit early
    if (was_special && (&special_bhv == bhv_)) return; // already in place
    if (!was_special) resume_ = bhv_; // NEXT_BHV_TIME_ is of no use from now
    apply_behaviour(seed, area, special_bhv); // never expires, never moves
    curr_frame_ = UINT32_MAX; // restarted by the next update_behaviour()
}

void sprite_t::drop_special(
        uint32_t *seed, T2IV area, flags_t state, int64_t time) {
    assert(state && ((special & state) == state));
    if (!set_flag(state, false)) return; // STATE was reset already, exit early
    if (get_flag(special)) return; // still in another special state
    curr_frame_ = UINT32_MAX; // restarted by the next update_behaviour()
    if (!resume_) {
        bhv_ = nullptr;
    } else {
        // PARENT_ is still RESUME_'s target, has_target() ignored it until now
        apply_behaviour(seed, area, *resume_);
        next_bhv_time_ = time + bhv_->choose_duration(seed); // clobbers RESUME_
    }
}

void sprite_t::set_sleep(uint32_t *seed, int64_t time, T2IV area, bool on) {
    if (on == get_flag(asleep)) return;
    if (on) { // sleep overrides hover, while drag keeps going
        // TODO: a dragged ex-interacting sprite has RESUME_ == nullptr;
        //       base_bhv() gonna crash if sleep gets initiated mid-drag
        pick_special(seed, area, asleep, lib_->sleep_bhv(seed, base_bhv()));
    } else if (get_flag(dragged)) { // woke up mid-drag
        drop_special(seed, area, dragged, time); // only to be re-picked
        pick_special(seed, area, dragged, lib_->drag_bhv(seed, base_bhv()));
    }
    drop_special(seed, area, (on) ? hovered : asleep, time);
}

void sprite_t::set_drag(
        uint32_t *seed, int64_t time, T2IV area, bool on, bool hover) {
    if (on == get_flag(dragged)) return;
    const bool keep_bhv = get_flag(asleep | controlled);
    if (on) {
        pick_special(seed, area, dragged,
                (keep_bhv) ? *bhv_ : lib_->drag_bhv(seed, base_bhv()));
        velocity_ = {}; // kept behaviours are not reapplied to clear velocity
        // drag pulls a sprite (unless inactive) out of interaction, ending it
        if (!keep_bhv && get_flag(interacting))
            terminate_interaction(seed, time, true);
    } else if (!keep_bhv && resume_ && hover) { // as in DP
        pick_special(seed, area, hovered, lib_->hover_bhv(seed, base_bhv()));
    }
    drop_special(seed, area, (on) ? hovered : dragged, time);
}

const behaviour_t *sprite_t::hover(
        uint32_t *seed, T2IV cursor, ENGD *engd) const {
    if (get_flag(special | interacting))
        return nullptr; // unlike DP, controlled ones too
    const auto &hover_bhv = lib_->hover_bhv(seed, *bhv_);
    // HOVER_BHV has to be under the cursor too, or it flickers in and out
    const auto prev_center = unit_->center(get_flag(left));
    const auto center = hover_bhv.center(get_flag(left));
    int64_t time_next = 0;
    AINF test = {0, 0, 0, UINT32_MAX}; // HOVER_BHV starts anew, from frame #0
    test.uuid = hover_bhv.advance(get_flag(left), 0, time_next, test.fcnt);
    if (!test.uuid) return nullptr;
    test.xdim = cursor.x - prev_center.x + center.x - (int32_t)position_.x;
    test.ydim = cursor.y + prev_center.y - center.y - (int32_t)position_.y;
    cEngineCallback(engd, ECB_TEST, intptr_t(&test));
    return (test.fcnt) ? &hover_bhv : nullptr;
}

sprite_t *sprite_t::pick_target(
        uint32_t *seed, const behaviour_t &bhv, const cast_t &cast) const {
    auto ic = find_in_map(cast, bhv.follow_target());
    if (!ic) return nullptr;
    assert(lib_->id() != bhv.follow_target()); // illegal to follow own library
    // [TODO:] DP tech doc allows self-follows but the DP base has 0 such cases
    //         (might be worth considering to prohibit on import?)
    return ic->sprites[RNG_LoadBounded(seed, ic->size)];
}

bool sprite_t::has_target() const {
    return !get_flag(special)
        && ((bhv_->follow_target()) ? !!parent_ : bhv_->follow());
}

void sprite_t::do_steer(uint32_t *seed, T2IV area,
        const conf_t::keybindings_t &kb, uint64_t kchr, uint64_t kcmd) {
    #define KEY(what) is_pressed(kb.what.get(), kchr, kcmd)
    if (get_flag(dragged)) return; // moving with the cursor, at zero velocity
    const T2IV dir{{KEY(r) - KEY(l), KEY(d) - KEY(u)}}; // Y goes down
    const float MUL_BOOST = 2.f;
    const float MUL_SPEED = (FRM_WAIT / 1000.f) * 100.f;
    const float coef = ((KEY(b)) ? MUL_BOOST * MUL_SPEED : MUL_SPEED)
                     * ((dir.x && dir.y) ? 0.70710678f : 1.f);
    const bool moving = dir.x || dir.y; // ^-- 1.f / sqrt(2.f)
    const auto &next = (moving != lib_->is_moving(*bhv_))
                     ? (moving) ? lib_->moving_bhv(seed, *bhv_)
                                : lib_->stationary_bhv(seed, *bhv_)
                     : *bhv_;
    if (&next != bhv_) { // group may have 0 behaviours of type, returning BHV_
        apply_behaviour(seed, area, next);
        set_flag(wanteffects, false);
        curr_frame_ = UINT32_MAX; // restarted by the next update_behaviour()
    }
    velocity_ = {{coef * dir.x, coef * dir.y}}; // apply_behaviour() zeroes it
    #undef KEY
}

bool sprite_t::move_behaviour(
        uint32_t *seed, int64_t time, T2IV area, T2IV cursor, float sq_cdr) {
    if (time < next_move_time_) return false;
    next_move_time_ = ((time > next_move_time_ + FRM_WAIT)
                      ? time : next_move_time_) + FRM_WAIT;
    if (has_target()) return follow_behaviour(seed, area);
    const auto dims = unit_->dims(get_flag(left));
    // player control: no rebounds, no cursor dodging; the clamp below stops
    // the sprite at the stage edges
    if (!get_flag(controlled)) {
        if (bound_crossed(velocity_.x, position_.x + dims.x, dims.x, area.x))
            velocity_.x = -velocity_.x;
        if (bound_crossed(velocity_.y, position_.y, dims.y, area.y))
            velocity_.y = -velocity_.y;
    }
    // fix facing to match movement direction if the latter flipped upon either
    // a rebound or the player's command; Y movement keeps the facing unlike DP
    const bool flip_1 = velocity_.x && ((velocity_.x < 0.f) != get_flag(left));
    if (flip_1) {
        position_.x += unit_->center(get_flag(left)).x
                     - unit_->center(!get_flag(left)).x;
        set_flag(left, !get_flag(left));
    }
    const bool flip_2 = !get_flag(controlled) && avoid_cursor(cursor, sq_cdr);
    position_.x += velocity_.x;
    position_.y += velocity_.y;
    // the rebound may push the sprite through a wall; keep it on stage
    const auto fdims = unit_->dims(get_flag(left));
    position_.x = std_clamp(position_.x, 0.f, (float)area.x - fdims.x);
    position_.y = std_clamp(position_.y, (float)fdims.y, (float)area.y);
    return flip_1 != flip_2; // two flips cancel out if both get applied
}

// DP's ReboundToAvoidCursor(): each axis is negated if the post-step center
// is within the radius and moving toward the cursor on that axis
bool sprite_t::avoid_cursor(T2IV cursor, float sq_cdr) {
    if (!sq_cdr) return false;
    const auto center = unit_->center(get_flag(left));
    const auto cx = position_.x + velocity_.x + center.x - cursor.x;
    const auto cy = position_.y + velocity_.y - center.y - cursor.y;
    if ((cx * cx + cy * cy) >= sq_cdr) return false;
    const auto prev_vx = velocity_.x; // also covers 'velocity_.x == 0' case
    if ((cx < 0.f) != (velocity_.x < 0.f)) velocity_.x = -velocity_.x;
    if ((cy < 0.f) != (velocity_.y < 0.f)) velocity_.y = -velocity_.y;
    const bool go_left = velocity_.x < 0.f;
    if ((velocity_.x == prev_vx) || (go_left == get_flag(left))) return false;
    position_.x += unit_->center(get_flag(left)).x - unit_->center(go_left).x;
    set_flag(left, go_left); // flip with the rebound
    return true;
}

static float fast_rsqrt(float x) { // I'm a John Carmack wannabe, mmkay?
    union { float f; uint32_t u; } y = {x};
    x *= -.5f;
    // technically, in C++ this is illegal - but a-okay for the future C port:
    y.u = (0xBE6EB3BFu - y.u) >> 1;
    y.f *= 1.5f + x * y.f * y.f; // repeat this line for better precision
    return y.f;
}

bool sprite_t::follow_behaviour(uint32_t *seed, T2IV area) {
    const T2FV curr{{position_.x + unit_->center(get_flag(left)).x,
                     position_.y - unit_->center(get_flag(left)).y}};
    if (parent_) { // target X/Y is an offset from the target's center
        const auto offset = bhv_->follow_offset(parent_->get_flag(left));
        const auto center = parent_->unit_->center(parent_->get_flag(left));
        velocity_ = {{parent_->position_.x + offset.x + center.x - curr.x,
                      parent_->position_.y + offset.y - center.y - curr.y}};
    } else { // target X/Y is area-based: 0 = min, 1 = max
        const auto offset = bhv_->follow_offset(false);
        velocity_ = {{offset.x * area.x - curr.x, offset.y * area.y - curr.y}};
    }
    const auto speed = bhv_->speed();
    const auto sq_dist = velocity_.x * velocity_.x + velocity_.y * velocity_.y;
    const bool movement = (speed > 0.f) && (sq_dist >= 1.f);
    if (!movement) {
        velocity_.x = velocity_.y = 0.f;
    } else if (sq_dist > speed * speed) {
        const auto step = speed * fast_rsqrt(sq_dist);
        velocity_.x *= step;
        velocity_.y *= step;
    } // otherwise, VELOCITY_ would bring the sprite to the exact ending spot
    const auto prev_unit = unit_;
    const bool prev_left = get_flag(left);
    if (movement && velocity_.x) set_flag(left, velocity_.x < 0.f);
    if (movement != get_flag(enroute)) { // images re-picked on stopping/moving
        set_flag(enroute, movement);
        unit_ = &lib_->follow_override(seed, *bhv_, movement);
    }
    if ((get_flag(left) == prev_left) && (unit_ == prev_unit)) {
        position_ = {{position_.x + velocity_.x, position_.y + velocity_.y}};
        return false;
    }
    position_ = {{curr.x + velocity_.x - unit_->center(get_flag(left)).x,
                  curr.y + velocity_.y + unit_->center(get_flag(left)).y}};
    return true;
}

void sprite_t::move_effect(bool reset) {
    if (!reset && !fx()->follow()) return;
    if (reset || (parent_->unit_ != parent_unit_)) { // a new image or side
        parent_unit_ = parent_->unit_;
        offset_ = fx()->gravity(get_flag(left), gravity_,
                parent_unit_->dims(parent_->get_flag(left)));
    }
    position_ = {{parent_->position_.x + offset_.x,
                  parent_->position_.y - offset_.y}};
    depth_ = (fx()->follow()) ? parent_->depth_ : position_.y;
}

void sprite_t::preinit_effect(sprite_t &parent, const effect_t &fx) {
    flags_ = effect;
    unit_ = &fx;
    parent_ = &parent;
    bhv_ = parent.bhv_; // the behaviour that deploys it
    next_rep_time_ = 0; // deploy ASAP
}

void sprite_t::init_effect(uint32_t *seed, int64_t time) {
    assert(get_flag(effect));
    uuid_ = 0;
    set_flag(left, parent_->get_flag(left));
    gravity_ = fx()->select_gravity(get_flag(left), seed);
    const auto span = fx()->duration(); // u = duration, v = repeat
    next_wait_time_ = (span.u) ? time + span.u : never;
    next_rep_time_ = (span.v) ? time + span.v : never;
    move_effect(true);
    advance(time, true);
    if (!uuid_) free(); // failed to load
}

void sprite_t::init_behaviour(const library_t &lib, uint32_t *seed,
        int64_t time, T2IV area, const cast_t &cast) {
    flags_ = {};
    parent_ = nullptr;
    unit_ = bhv_ = nullptr; // no previous behaviour
    uuid_ = 0;
    lib_ = &lib;
    velocity_ = {};
    next_bhv_time_ = next_move_time_ = next_frame_time_ = time;
    const bool changed = next_behaviour(seed, time, area, cast);
    depth_ = position_.y;
    advance(time, changed);
    if (!uuid_) free(); // failed to load, never placed
}

void sprite_t::update_behaviour(uint32_t *seed, int64_t time, T2IV area,
        const cast_t &cast, T2IV cursor, float sq_cdr) {
    if (get_flag(effect)) return;
    printf("[DBG] UPDATE_BHV %s time=%lld next_bhv_time=%lld "
            "special=%d interacting=%d\n",
            lib_->name().str, (long long)time, (long long)next_bhv_time_,
            (int)get_flag(special), (int)get_flag(interacting));
    const bool changed = next_behaviour(seed, time, area, cast);
    const bool flipped = move_behaviour(seed, time, area, cursor, sq_cdr);
    depth_ = position_.y;
    advance(time, changed || flipped);
}

void sprite_t::track_parent(uint32_t *seed, int64_t time) {
    // a follower turning with its parent is redeployed on the other side
    const bool flipped = fx()->follow()
            && (get_flag(left) != parent_->get_flag(left));
    if (flipped) {
        set_flag(left, parent_->get_flag(left));
        gravity_ = fx()->select_gravity(get_flag(left), seed);
    }
    move_effect(flipped);
    advance(time, flipped);
}

bool sprite_t::update_effect(uint32_t *seed, int64_t time) {
    const bool moved_on = parent_moved_on();
    if (moved_on) next_rep_time_ = never;
    if ((next_wait_time_ != never) ? (time >= next_wait_time_) : moved_on) {
        if (next_rep_time_ == never)
            free();
        else
            uuid_ = 0; // waiting
        return false;
    }
    track_parent(seed, time);
    return true;
}

bool sprite_t::repeat_effect(int64_t time) {
    if (time < next_rep_time_) return false;
    next_rep_time_ = never;
    return !parent_moved_on();
}

bool sprite_t::wake_effect(uint32_t *seed, int64_t time) {
    if (repeat_effect(time)) {
        init_effect(seed, time);
        return !is_free();
    }
    if (parent_moved_on()) free();
    return false;
}

void sprite_t::preinit_speech(sprite_t &parent, const speech_t &initial) {
    flags_ = effect | speech;
    unit_ = &initial;
    parent_ = &parent;
    bhv_ = parent.bhv_; // no speech at spawn, as parent_moved_on() == false
    uuid_ = 0;
    next_wait_time_ = next_rep_time_ = 0; // random speeches allowed at once
}

bool sprite_t::do_speech(uint32_t *seed, int64_t time, uint64_t chance) {
    // controlled characters never speak; see DP's SendToCustomDestination()
    if (!parent_moved_on() || parent_->get_flag(controlled)) return false;
    // screw the exact type: it's an effect, so it can be either special or not
    const bool was_special = set_flag(special, parent_->get_flag(special));
    // random lines need the cooldown to be over and no target to follow;
    // in special states the target is kept but ignored, see has_target()
    const bool random = (time >= next_rep_time_)
                     && (get_flag(special) || !parent_->parent_);
    const speech_t *speech = nullptr; // silent when resuming, as in DP
    if (parent_->get_flag(hovered)) { // random line on enter but not from drag
        if (!was_special && random)
            speech = parent_->lib_->force_random_speech(seed, *parent_->bhv_);
    } else if (get_flag(special)) { // sleep or drag: the start line only
        speech = parent_->bhv_->bgn_speech();
    } else if (!was_special) {
        speech = parent_->lib_->transition_speech(
                seed, (random) ? chance : 0, *bhv_, *parent_->bhv_);
    }
    bhv_ = parent_->bhv_;
    if (!speech) return false;
    const auto cooldown = next_rep_time_;
    unit_ = speech;
    init_effect(seed, time);
    if (!is_free()) return true; // loaded, reporting success
    unit_ = speech;
    next_wait_time_ = 0;
    next_rep_time_ = cooldown;
    return false; // failed to load, going idle
}

bool sprite_t::update_speech(uint32_t *seed, int64_t time, uint64_t chance) {
    if (do_speech(seed, time, chance)) return true; // replaced in-situ
    if (time >= next_wait_time_) {
        uuid_ = 0; // idle
        return false;
    }
    track_parent(seed, time);
    return true;
}

string_view_t sprite_t::name() const {
    assert(!get_flag(effect));
    return lib_->name();
}

bool sprite_t::parent_moved_on() const {
    return parent_->bhv_ != bhv_;
}

uint32_t sprite_bank_t::get_capacity(
        const selection_t &sel, bool fx, bool spk) {
    uint32_t retn = 0;
    for (auto &s : sel)
        retn += s.count * (((fx) ? s.lib->max_effects() + 1 : 1)
                        + ((spk && s.lib->first_speech()) ? 1 : 0));
    return retn;
}

sprite_bank_t::~sprite_bank_t() {
    for (auto &c : cast_) free(c.second.sprites);
    for (size_t iter = capacity_; iter; free(sprites_[--iter])) {}
    for (auto *tkt : inter_board_) free(tkt);
    free(sprites_);
    free(display_);
    free(elem_);
}

sprite_bank_t::sprite_bank_t(const selection_t &sel, uint32_t *seed,
        int64_t time, T2IV area, bool effects, bool speech,
        const conf_t::spin_t &speech_chance,
        const conf_t::spin_t &cursor_dodge,
        const conf_t::keybindings_t &p1, const conf_t::keybindings_t &p2)
: capacity_(get_capacity(sel, effects, speech))
, waiting_(capacity_)
, shown_(0)
, area_(area)
, effects_(effects)
, speech_(speech)
, speech_chance_(speech_chance)
, cursor_dodge_(cursor_dodge)
, p1_{p1, nullptr}
, p2_{p2, nullptr}
, grab_{}
, active_(nullptr)
, menu_target_(nullptr)
, menu_pending_(false)
, buttons_(0) {
    sprites_ = (typeof(sprites_))realloc(
                    nullptr, capacity_ * sizeof(*sprites_));
    display_ = (typeof(display_))realloc(
                    nullptr, capacity_ * sizeof(*display_));
    elem_ = (typeof(elem_))realloc(
                    nullptr, (area_.y + 1) * 4 * sizeof(*elem_));
    for (uint32_t iter = (area_.y + 1) * 4; iter; elem_[--iter] = nullptr) {}
    for (uint32_t iter = 0; iter < capacity_; iter++)
        sprites_[iter] = (typeof(*sprites_))realloc(nullptr, sizeof(sprite_t));
    for (auto &s : sel) {
        auto &curr = cast_[s.lib->id()];
        curr.size = 0;
        curr.sprites = (typeof(curr.sprites))realloc(
                            nullptr, s.count * sizeof(*curr.sprites));
        for (uint32_t iter = 0; iter < s.count; iter++)
            if (auto bhv = add_behaviour(*s.lib, seed, time))
                curr.sprites[curr.size++] = bhv;
        if (!curr.size) {
            free(curr.sprites);
            cast_.erase(s.lib->id());
        } else if (curr.size < s.count) {
            curr.sprites = (typeof(curr.sprites))realloc(curr.sprites,
                                curr.size * sizeof(*curr.sprites));
        }
    }
}

sprite_t *sprite_bank_t::add_behaviour(
        const library_t &lib, uint32_t *seed, int64_t time) {
    assert(shown_ < waiting_);
    auto slot = sprites_[shown_];
    // one ticket per interaction the library can field
    for (size_t i = 0; i < lib.interaction_count(); i++) {
        const auto &inter = lib.interaction(i);
        const auto cap = inter.max_participants();
        interaction_ticket_t *tkt = (interaction_ticket_t*)realloc(
                       nullptr, sizeof(*tkt) + cap * sizeof(sprite_t*));
        tkt->def = &inter;
        tkt->due = time + inter.duration().u
                 + RNG_LoadBounded(seed, inter.duration().v);
        tkt->ntargets = 0;
        tkt->initiator = slot;
        inter_board_.emplace_back(tkt);
    }
    slot->init_behaviour(lib, seed, time, area_, cast_);
    if (slot->is_free()) return nullptr;
    shown_++;
    const auto placeholder = (speech_) ? lib.first_speech() : nullptr;
    if (placeholder && (shown_ < waiting_)) // the character's speech slot
        sprites_[--waiting_]->preinit_speech(*slot, *placeholder);
    return slot;
}

sprite_t *sprite_bank_t::add_effect(sprite_t &parent, const effect_t &fx) {
    if (shown_ >= waiting_) return nullptr; // no more space in the pool
    // initialize the bare minimum and put the effect on the wait list
    sprites_[--waiting_]->preinit_effect(parent, fx);
    return sprites_[waiting_];
}

void sprite_bank_t::deploy_effects(sprite_t &chr) {
    // the flag first: cleared even when EFFECTS_ is off, so that turning it
    // on mid-run doesn't deploy the effects of an earlier behaviour change
    if (chr.set_flag(sprite_t::wanteffects, false) && effects_)
        for (auto &fx : chr.bhv_->effects()) add_effect(chr, *fx);
}

void sprite_bank_t::handle_input(
        uint32_t *seed, int64_t time, const input_t &in) {
    const auto held = (in.attr & UFR_MOUS) ? in.attr : 0u;
    const auto pressed = held & ~buttons_;
    const auto released = buttons_ & ~held;
    buttons_ = held;
    sprite_t *under = ((held & UFR_MOUS) && (in.isel < shown_))
                    ? sprites_[in.isel] : nullptr;
    if (under && under->get_flag(sprite_t::effect)) // effects pick the owner
        under = under->parent_;
    if (under && (released & UFR_RBTN)) { // see menu_request()
        menu_target_ = under;
        menu_pending_ = true;
    }
    if (active_ && active_->get_flag(sprite_t::dragged)) {
        if (held & UFR_LBTN) { // still dragged, nothing else to do
            active_->position_ = {{in.cursor.x + grab_.x,
                                   in.cursor.y + grab_.y}};
            return;
        }
        active_->set_drag(seed, time, area_, false, in.hover); // dropped
    }
    if (active_ && (!in.hover || (under != active_)
            || !active_->get_flag(sprite_t::hovered))) {
        active_->drop_special(seed, area_, sprite_t::hovered, time);
        active_ = nullptr;
    }
    if (under && (pressed & UFR_LBTN)) { // grabbed, which ends its hover
        (active_ = under)->set_drag(seed, time, area_, true, in.hover);
        grab_ = {{under->position_.x - in.cursor.x,
                  under->position_.y - in.cursor.y}};
    }
    if (!active_ && in.hover && under && under->bhv_
            && !(held & (UFR_LBTN | UFR_MBTN | UFR_RBTN))) // no buttons held
        if (auto hover_bhv = under->hover(seed, in.cursor, in.engd))
            (active_ = under)->pick_special(
                    seed, area_, sprite_t::hovered, *hover_bhv);
}

void sprite_bank_t::remove_sprite(sprite_t &chr, bool all) {
    const auto lib = chr.lib_; // .LIB_ can stay valid after free(), but still
    do { // unlinking player control, hover, and menu
        const auto ic = find_in_map(cast_, lib->id());
        assert(ic);
        sprite_t *cs[] = {&chr};
        const sprite_t::cast_t::mapped_type one{1, cs};
        const sprite_t::cast_t::mapped_type *tgt = (all) ? ic : &one;
        for (size_t iter = tgt->size; iter; iter--) {
            if (tgt->sprites[iter - 1] == p1_.chr) p1_.chr = nullptr;
            if (tgt->sprites[iter - 1] == p2_.chr) p2_.chr = nullptr;
            if (tgt->sprites[iter - 1] == active_) active_ = nullptr;
            if (tgt->sprites[iter - 1] == menu_target_) menu_target_ = nullptr;
        }
    } while (false);
    auto is_tgt = [&](const sprite_t *sp) {
        if (!sp) return false;
        if (sp->get_flag(sprite_t::effect)) sp = sp->parent_;
        return (all) ? (sp->lib_ == lib) : (sp == &chr);
    };
    auto recycle = [&](uint32_t iter, bool side) {
        if (!is_tgt(sprites_[iter])) return false;
        sprites_[iter]->free();
        bool gone = !try_recycle(
                iter, (side) ? waiting_++ : --shown_, UINT32_MAX, sprites_);
        assert_and_discard(gone, gone);
        return true;
    };
    // all three loops below go in directions compatible with try_recycle()
    for (uint32_t iter = waiting_; iter < capacity_; iter++)
        recycle(iter, true); // waiting effects first
    for (uint32_t iter = shown_; iter; iter--)
        if (sprites_[iter - 1]->get_flag(sprite_t::effect))
            recycle(iter - 1, false); // active effects second
    for (uint32_t iter = shown_; iter; iter--)
        if (!sprites_[iter - 1]->get_flag(sprite_t::effect) // behaviours third
        &&  !recycle(iter - 1, false) && is_tgt(sprites_[iter - 1]->parent_))
            sprites_[iter - 1]->parent_ = nullptr; // unlinking follow targets
    // now amending the cast itself
    auto &cast = cast_[lib->id()];
    if (all) cast.size = 0;
    for (size_t iter = cast.size; iter; iter--)
        if ((cast.sprites[iter - 1] == &chr) && --cast.size) {
            cast.sprites[iter - 1] = cast.sprites[cast.size];
            cast.sprites = (typeof(cast.sprites))realloc(
                            cast.sprites, cast.size * sizeof(*cast.sprites));
            break;
        }
    if (cast.size) return;
    free(cast.sprites);
    cast_.erase(lib->id());
}

void sprite_bank_t::toggle_sleep(
        uint32_t *seed, int64_t time, sprite_t &chr, bool all) {
    const bool on = !chr.get_flag(sprite_t::asleep);
    auto put_to_sleep = [&](sprite_t &c) {
        c.set_sleep(seed, time, area_, on);
        if (on && c.get_flag(sprite_t::controlled)) // release control
            toggle_control(seed, time, c, (&c == p1_.chr) ? p1_ : p2_);
    };
    const auto ic = find_in_map(cast_, chr.lib_->id());
    assert(!all || ic);
    sprite_t *cs[] = {&chr};
    const sprite_t::cast_t::mapped_type one{1, cs}, *tgt = (all) ? ic : &one;
    for (size_t iter = tgt->size; iter; )
        put_to_sleep(*tgt->sprites[--iter]);
    // an interaction is a group activity: its participants sleep/wake together
    if (chr.get_flag(sprite_t::interacting)) {
        put_to_sleep(*chr.tkt_->initiator);
        for (size_t i = 0; i < chr.tkt_->ntargets; i++)
            put_to_sleep(*chr.tkt_->targets[i]);
    }
}

void sprite_bank_t::toggle_control(
        uint32_t *seed, int64_t time, sprite_t &chr, player_t &player) {
    const bool on = (player.chr != &chr);
    auto &other = (&player == &p1_) ? p2_ : p1_;
    if (player.chr)
        player.chr->drop_special(seed, area_, sprite_t::controlled, time);
    player.chr = (on) ? &chr : nullptr;
    if (!on) return;
    if (other.chr == &chr) other.chr = nullptr;
    if (&chr == active_) { // ending its drag or hover, see set_drag()
        chr.set_drag(seed, time, area_, false, false);
        chr.drop_special(seed, area_, sprite_t::hovered, time);
        active_ = nullptr;
    }
    // unlike hover or drag, sleep and control exclude each other
    chr.set_sleep(seed, time, area_, false); // see toggle_sleep()
    // reapplied in place, dropping any follow animation; menu actions come
    // between updates, so only the effects of waking up and of the reapply
    // are pending, both dropped as in DP's SendToCustomDestination()
    chr.pick_special(seed, area_, sprite_t::controlled, *chr.bhv_);
    chr.set_flag(sprite_t::wanteffects, false);
    if (chr.get_flag(sprite_t::interacting)) // taking control ends interaction
        chr.terminate_interaction(seed, time, true);
}

void sprite_bank_t::menu_action(uint32_t *seed, int64_t time, action_t action) {
    if (!menu_target_ || menu_target_->is_free()) return;
    switch (action) {
        case remove_one: remove_sprite(*menu_target_, false); break;
        case remove_all: remove_sprite(*menu_target_, true); break;
        case sleep_one: toggle_sleep(seed, time, *menu_target_, false); break;
        case sleep_all: toggle_sleep(seed, time, *menu_target_, true); break;
        case control_p1: toggle_control(seed, time, *menu_target_, p1_); break;
        case control_p2: toggle_control(seed, time, *menu_target_, p2_); break;
    }
}

bool sprite_bank_t::try_recycle(uint32_t iter, uint32_t if_free,
        uint32_t if_not, sprite_t **sprites) {
    auto temp = sprites[iter];
    sprites[iter] = sprites[if_free];
    if (!temp->is_free()) {
        sprites[if_free] = sprites[if_not];
    } else {
        if_not = if_free;
    }
    return !(sprites[if_not] = temp)->is_free();
}

bool sprite_bank_t::inter_eligible(const sprite_t &sp) {
    return !sp.get_flag(
                sprite_t::interacting | sprite_t::special | sprite_t::effect);
}

T2FV sprite_bank_t::sprite_center(const sprite_t &sp) {
    const auto center = sp.unit_->center(sp.get_flag(sprite_t::left));
    return (T2FV){{sp.position_.x + center.x, sp.position_.y - center.y}};
}

bool sprite_bank_t::inter_in_range(const sprite_t &a, T2FV c_b, uint16_t pr) {
    const auto c_a = sprite_center(a);
    const T2FV dist{{c_a.x - c_b.x, c_a.y - c_b.y}};
    return (dist.x * dist.x + dist.y * dist.y) <= (float)pr * pr;
}

// TODO: has to do for now, but this method is the FIRST & FOREMOST improvement
//       candidate, with its murderous O(sprites) complexity
sprite_t *sprite_bank_t::inter_recruit(T2FV center, int16_t proximity,
        const sprite_t::cast_vec_t *casts, size_t n_casts) const {
    for (size_t ci = 0; ci < n_casts; ci++)
        for (size_t iter = casts[ci].size; iter; iter--) {
            const auto sp = casts[ci].sprites[iter - 1];
            if (inter_eligible(*sp) && inter_in_range(*sp, center, proximity))
                return sp;
        }
    return nullptr;
}

bool sprite_bank_t::inter_try_launch(interaction_ticket_t &tkt,
        uint32_t *seed, int64_t time) {
    sprite_t &init = *tkt.initiator;
    const interaction_t &def = *tkt.def;
    if (time < tkt.due) return false; // not due yet
    if (init.is_free() || !inter_eligible(init)) {
        printf("[DBG] INELIGIBLE %s free=%d elig=%d\n", init.lib_->name().str,
                (int)init.is_free(), (int)inter_eligible(init));
        return false;
    }
    printf("[DBG] TRY_LAUNCH init=%s prox=%u quorum=%d ntargets=%zu\n",
            init.lib_->name().str, (unsigned)def.proximity(),
            (int)def.is_quorum(), def.targets().size());
    // commit INIT up front: the flag makes it ineligible, so it can't recruit
    // itself, while a second instance of its library still can
    init.set_flag(sprite_t::interacting, true);
    init.tkt_ = &tkt;
    const T2FV center = sprite_center(init);
    auto recruit = [&](const sprite_t::cast_vec_t *cands, size_t nc) {
        if (!nc) {
            printf("[DBG]   target: EMPTY-CAST\n");
            return (sprite_t*)nullptr;
        }
        auto r = inter_recruit(center, def.proximity(), cands, nc);
        if (!r) printf("[DBG]   target: NONE\n");
        return r;
    };
    // a quorum recruits all-or-nothing, so no request holds a part while
    // waiting, and the recruits are assigned at once, never kept
    size_t nt = 0;
    bool all = true;
    if (def.is_plural()) {
        for (const auto &target : def.targets()) {
            std::vector<sprite_t::cast_vec_t> candidates;
            if (const auto it = find_in_map(cast_, target.first))
                candidates.emplace_back(*it);
            if (auto r = recruit(candidates.data(), candidates.size()))
                tkt.targets[nt++] = r;
            else all = false;
        }
    } else { // 'one': one recruit, from any target lib
        std::vector<sprite_t::cast_vec_t> candidates;
        for (const auto &target : def.targets())
            if (const auto it = find_in_map(cast_, target.first))
                candidates.emplace_back(*it);
        if (auto r = recruit(candidates.data(), candidates.size()))
            tkt.targets[nt++] = r;
        else all = false;
    }
    tkt.ntargets = nt;
    // quorum requires all targets; any launches with whatever subset succeeded
    if ((def.is_quorum()) ? !all : !nt) {
        printf("[DBG]   FAIL all=%d picks=%zu/%zu\n", (int)all,
                nt, def.targets().size());
        init.set_flag(sprite_t::interacting, false); // failed, uncommit INIT
        return false;
    }
    // every participant points at this ticket while it interacts, so a follow
    // target resolves against the roster, never the whole cast
    for (size_t i = 0; i < nt; i++) tkt.targets[i]->tkt_ = &tkt;
    // hand each participant its starting behaviour and its group member parent;
    // the board is done with them after this
    auto assign = [&](sprite_t &who, const std::vector<bhv_id_t> &starts) {
        const auto bhv
                = who.lib_->get(starts[RNG_LoadBounded(seed, starts.size())]);
        assert(bhv);
        // fail loudly if there's no behaviour to work with
        who.parent_ = (bhv->follow_target())
                    ? sprite_t::in_interaction(tkt, bhv->follow_target())
                    : nullptr;
        who.set_flag(sprite_t::interacting, true);
        who.apply_behaviour(seed, area_, *bhv);
        who.next_bhv_time_ = time + bhv->choose_duration(seed);
    };
    assign(init, def.initiator());
    for (size_t i = 0; i < nt; i++)
        assign(*tkt.targets[i], def.targets().at(tkt.targets[i]->lib_->id()));
    tkt.due = never; // active: not due until re-armed at interaction end
    printf("[DBG] LAUNCHED %s picks=%zu\n", init.lib_->name().str, nt);
    return true;
}

void sprite_bank_t::update(uint32_t *seed, int64_t time, const input_t &in) {
    const float sq_cdr = in.hover * cursor_dodge_.get() * cursor_dodge_.get();
    const auto speech_chance
            = (uint64_t(speech_chance_.get()) << 32) / speech_chance_.max();
    handle_input(seed, time, in);
    // after the input, so that drags ended there are accounted for
    if (p1_.chr) p1_.chr->do_steer(seed, area_, p1_.keys, in.kchr, in.kcmd);
    if (p2_.chr) p2_.chr->do_steer(seed, area_, p2_.keys, in.kchr, in.kcmd);
    // before the behaviours, so input-driven special states are accounted;
    // off pauses the board, the pending requests and arming survive it
    for (uint32_t iter = (in.interaction) ? 0 : inter_board_.size();
            iter < inter_board_.size(); iter++)
        inter_try_launch(*inter_board_[iter], seed, time);
    // behaviours first, as followers need updated positions
    for (uint32_t iter = 0; iter < shown_; iter++) {
        auto &chr = *sprites_[iter];
        chr.update_behaviour(seed, time, area_, cast_, in.cursor, sq_cdr);
        deploy_effects(chr);
    }
    // backwards, so that swapped-in slots are already updated
    for (uint32_t iter = (effects_ || speech_) ? shown_ : 0; iter--; ) {
        auto &fx = *sprites_[iter];
        if (!fx.get_flag(sprite_t::effect)) continue;
        if (fx.get_flag(sprite_t::speech)) {
            if (fx.update_speech(seed, time, speech_chance)) continue;
        } else {
            // fires when duration >= repeat: effect spawns more of itself
            if (fx.repeat_effect(time)) add_effect(*fx.parent_, *fx.fx());
            if (fx.update_effect(seed, time)) continue;
        }
        if (!try_recycle(iter, --shown_, --waiting_, sprites_)) waiting_++;
    }
    // forwards, for the same reason; this deploys new effects too
    for (uint32_t iter = waiting_; iter < capacity_; iter++) {
        auto &fx = *sprites_[iter];
        assert(fx.get_flag(sprite_t::effect));
        // wakes due effects: those just added and those with duration < repeat
        bool awake = (fx.get_flag(sprite_t::speech))
                   ? fx.do_speech(seed, time, speech_chance)
                   : fx.wake_effect(seed, time);
        if ((awake || fx.is_free())
                && try_recycle(iter, waiting_++, shown_, sprites_)) shown_++;
    }
    if (shown_ <= 1) { // do not sort if there are no sprites to sort
        if (shown_ == 1) display_[0] = sprites_[0]->display();
    } else {
        // DPE's SortByY(): a stable bucket sort on DEPTH_; SORT_ is the bucket
        // linkage, at equal depth effects precede non-effects, and off-screen
        // depths go to the very end
        int32_t ymax = -1;
        for (uint32_t iter = shown_; iter; ) {
            int32_t ycur = 0;
            auto sp = sprites_[--iter];
            if ((sp->depth_ >= 0) && (sp->depth_ <= 2 * area_.y)) {
                ycur = 2 * (sp->depth_ + 1) + sp->get_flag(sprite_t::effect);
                ymax = std_max(ymax, ycur);
            }
            sp->sort_ = elem_[ycur];
            elem_[ycur] = sp;
        }
        for (int32_t iter = std_max(ymax, 0), next = 0; iter >= 0; iter--)
            while (auto sp = elem_[iter]) {
                elem_[iter] = sp->sort_;
                display_[next] = sp->display();
                sprites_[next++] = sp;
            }
    }
}
