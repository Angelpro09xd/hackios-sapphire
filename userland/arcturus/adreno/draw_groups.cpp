// SPDX-License-Identifier: MIT
#include "adreno/draw_groups.hpp"

#include <algorithm>
#include <cstring>

#include "adreno/draw_packets.hpp"
#include "adreno/packets.hpp"

namespace arcturus::engine::draw_groups {

using namespace a6xx;
using registers::Held;

static constexpr uint32_t kModes = CP_SET_DRAW_STATE__0_BINNING | CP_SET_DRAW_STATE__0_GMEM | CP_SET_DRAW_STATE__0_SYSMEM;

void Groups::clear() {
    held.clear();
    staticSet = 0;
    registers = set = second = 0;
}

void State::reserve(size_t count) {
    const size_t needed = mostOfGroup((**this).registers, count);
    if (needed <= slot_) return;
    const size_t slot = std::max({needed, 2 * slot_, size_t(1024)});
    std::vector<uint32_t> slots(kGroups * kSlotsOfGroup * slot);
    if (slot_ != 0) {
        for (size_t i = 0; i < kGroups * kSlotsOfGroup; i++) std::copy_n(&slots_[i * slot_], slot_, &slots[i * slot]);
    }
    slots_ = std::move(slots);
    slot_ = slot;
}

// The group of each page of 64 registers, and which of the page's are the program's (every bound below is a page's)
struct Pages {
    uint8_t group[Held::kRegisters / 64];
    uint64_t program[Held::kRegisters / 64];
    Pages() {
        for (uint32_t page = 0; page < Held::kRegisters / 64; page++) {
            const uint32_t reg = page * 64;
            group[page] = reg >= 0xa800 && reg < 0xc000 ? 1 : reg >= 0x8000 && reg < 0x8800 ? 2 : reg >= 0x8800 && reg < 0x9000 ? 3 :
                          reg >= 0x9000 && reg < 0x9800 ? 4 : reg >= 0x9800 && reg < 0xa800 ? 5 : 6;
            program[page] = 0;
            for (uint32_t k = 0; k < 64; k++) program[page] |= uint64_t(registers::programRegister(reg + k)) << k;
        }
    }
};
static const Pages kPagesOf;

static inline uint32_t groupOf(uint32_t reg, bool oneProgram) {
    if (reg >= Held::kRegisters) return registers::programRegister(reg) ? (oneProgram ? 1 : 0) : 6;
    if (kPagesOf.program[reg / 64] >> (reg % 64) & 1) return oneProgram ? 1 : 0;
    return kPagesOf.group[reg / 64];
}

// Those of a page's registers BITS that are GROUP's
static inline uint64_t ofGroup(uint32_t page, uint64_t bits, uint32_t group, bool oneProgram) {
    const uint64_t program = kPagesOf.program[page];
    uint64_t mine = kPagesOf.group[page] == group ? bits & ~program : 0;
    if (group == (oneProgram ? 1u : 0u)) mine |= bits & program;
    return mine;
}

// REG holds VALUE from now on, and this draw wrote it (WROTE: a bit for each register of HELD's pages); false when there is
// no place for it
static bool hold(Groups& g, uint64_t* wrote, uint32_t reg, uint32_t value) {
    if (reg >= Held::kRegisters) return false;
    const uint16_t page = uint16_t(reg / 64);
    if (g.held.page[page] == 0) {
        if (g.held.pages == Held::kPages) return false;
        g.held.written[g.held.pages] = 0;
        uint16_t* end = g.order + g.held.pages;
        uint16_t* at = std::upper_bound(g.order, end, page);
        std::copy_backward(at, end, end + 1);
        *at = page;
        g.held.page[page] = uint8_t(++g.held.pages);
    }
    const uint32_t place = g.held.page[page] - 1u;
    const uint64_t bit = 1ull << (reg % 64);
    g.registers += (g.held.written[place] & bit) == 0;
    g.held.written[place] |= bit;
    g.held.value[place][reg % 64] = value;
    wrote[place] |= bit;
    return true;
}

static bool changesNothing(const Groups& g, uint32_t reg, const uint32_t* values, uint32_t count) {
    for (uint32_t k = 0; k < count; k++) {
        if (registers::programRegister(reg + k) || !g.held.holds(reg + k, values[k])) return false;
    }
    return true;
}

Done appendCpp(pm4::Stream& to, const pm4::Stream& from, Groups& g, uint32_t* slots, size_t slot, const Place& place, const How& how) {
    const bool oneProgram = (how.is & How::kOneProgram) != 0;
    Done done;
    // (kept from draw to draw: some hundred draws a frame, each with seven streams made and freed, was a good part of them)
    static thread_local pm4::Stream own[kGroups], content;
    for (pm4::Stream& o : own) o.clear();
    uint64_t wrote[Held::kPages] = {};
    auto slotOf = [&](uint32_t group, bool second) { return slots + (group * kSlotsOfGroup + 1 + second) * slot; };
    // the groups the draw changes set, before it
    auto set = [&]() -> bool {
        uint32_t entries[3 * (kGroups + 1)], n = 0;
        auto entry = [&](uint32_t group, uint32_t words, uint32_t flags, uint64_t gpu) {
            entries[n++] = setDrawState0(words, kModes | flags, group);
            entries[n++] = uint32_t(gpu);
            entries[n++] = uint32_t(gpu >> 32);
        };
        bool program = false;
        if (how.staticGpu != 0 && (how.staticGpu != g.staticSet || (how.is & How::kStaticsEveryDraw))) {
            // (DIRTY: it loads the program's code and immediates, as the program group's did; the resources' group is set
            // again after it below, as after a program group)
            entry(0, how.staticWords, CP_SET_DRAW_STATE__0_DIRTY, how.staticGpu);
            g.staticSet = how.staticGpu;
            /*
             * Group 0 holds the static group now, not the program group the draw before may have set: that one is to be
             * set again before the next draw that has none -- not taken for still there because its words are the same.
             * And the other way round below: a program group set takes group 0 from the static group. Without both, a
             * pass whose draws took turns with and without a static group (RenderBox's large text: its path and
             * accumulator draws) ran draws with another draw's program and state -- the weather widget's temperature and
             * its lines under it not drawn at all in WidgetRenderer (30.11; metal_gmem_off's NoStatics brought them back).
             */
            g.set &= (how.is & How::kStaticsAllAfter) ? 0u : ~1u;
            program = true;
            done.is |= Done::kStaticSet;
        }
        for (uint32_t group = 0; group < kGroups; group++) {
            const uint32_t bit = 1u << group;
            // (a program set anew invalidates what the stages had loaded: the resources' group set again after it, as
            // turnip's DIRTY shader states are, whatever it holds)
            if (group == 1 && program) g.set &= ~bit;
            if (own[group].size() == 0 && (g.set & bit)) continue;
            // the registers of the group this draw left out, as the pass last had them -- only the last group set before a
            // drawn draw is run, so it holds all of them --, then the draw's own words
            content.clear();
            for (uint32_t i = 0; i < g.held.pages; i++) {
                const uint32_t page = g.order[i], at = g.held.page[page] - 1u;
                for (uint64_t left = ofGroup(page, g.held.written[at] & ~wrote[at], group, oneProgram); left != 0;) {
                    const uint32_t k = uint32_t(__builtin_ctzll(left));
                    const uint64_t past = ~(left >> k);
                    const uint32_t n = past == 0 ? 64 : uint32_t(__builtin_ctzll(past));
                    content.registers(page * 64 + k, &g.held.value[at][k], n);
                    if (k + n >= 64) break;
                    left &= ~0ull << (k + n);
                }
            }
            content.appendWords(own[group].words());
            const std::vector<uint32_t>& c = content.words();
            if (c.empty()) continue;
            const bool second = (g.second & bit) != 0;
            if ((g.set & bit) && c.size() == g.words[group] && std::memcmp(c.data(), slotOf(group, second), 4 * c.size()) == 0) {
                done.same++;
                continue;
            }
            if (c.size() > slot || done.used + c.size() > place.room) {
                done.is |= Done::kFull;
                return false;
            }
            std::copy(c.begin(), c.end(), slotOf(group, !second));
            std::copy(c.begin(), c.end(), place.words + done.used);
            g.second ^= bit;
            g.set |= bit;
            g.words[group] = uint32_t(c.size());
            if (group == 0) g.staticSet = 0, program = true;
            // (DIRTY on the programs': it loads state, which runs again however the group was set before -- turnip's)
            entry(group, uint32_t(c.size()), group <= 1 || (how.is & How::kAllDirty) ? CP_SET_DRAW_STATE__0_DIRTY : 0u, place.gpu + 4ull * done.used);
            done.used += (uint32_t(c.size()) + kAlignWords - 1) / kAlignWords * kAlignWords;
            done.built[group]++;
            done.words[group] += uint32_t(c.size());
            done.own[group] += uint32_t(own[group].size());
        }
        if (n != 0) to.packet(CP_SET_DRAW_STATE, entries, n);
        for (pm4::Stream& o : own) o.clear();
        std::fill(std::begin(wrote), std::end(wrote), 0);
        return true;
    };
    const std::vector<uint32_t>& w = from.words();
    to.packet(pm4::kNop, nullptr, 0);
    for (size_t i = 0; i < w.size();) {
        const pm4::Header h = packets::ownHeader(w[i]);
        const uint32_t* words = h.count ? &w[i + 1] : nullptr;
        i += 1 + h.count;
        if (h.kind == pm4::Header::kRegisters) {
            done.packets++;
            if (changesNothing(g, h.reg, words, h.count)) continue;
            done.kept++;
            for (uint32_t k = 0, n; k < h.count; k += n) {
                const uint32_t group = groupOf(h.reg + k, oneProgram);
                for (n = 1; k + n < h.count && groupOf(h.reg + k + n, oneProgram) == group;) n++;
                own[group].registers(h.reg + k, words + k, n);
                bool all = true;
                for (uint32_t j = 0; j < n; j++) all = hold(g, wrote, h.reg + k + j, words[k + j]) && all;
                if (!all) to.registers(h.reg + k, words + k, n);   // (held by nobody: in the stream, for every tile)
            }
            continue;
        }
        switch (h.opcode) {
        case CP_LOAD_STATE6: case CP_LOAD_STATE6_GEOM: case CP_LOAD_STATE6_FRAG:
            own[h.count != 0 && registers::programLoad(h.opcode, words[0]) && !oneProgram ? 0 : 1].packet(h.opcode, words, h.count);
            continue;
        case CP_DRAW_INDX_OFFSET: case CP_DRAW_INDIRECT_MULTI:
            if (!set()) return done;
            break;
        case pm4::kNop: case CP_WAIT_MEM_GTE: case CP_SKIP_IB2_ENABLE_GLOBAL: case CP_WAIT_FOR_IDLE: case CP_WAIT_REG_MEM:
        case CP_EVENT_WRITE: case CP_SET_MODE: case CP_SET_VISIBILITY_OVERRIDE: case CP_SET_MARKER: case CP_REG_TO_MEM:
        case pm4::kMemcpy: case pm4::kWaitMemWrites: case pm4::kWaitForMe:
            break;
        default:
            // (what the registers hold is no longer known here: every group set again before the next draw)
            g.set = 0;
            g.staticSet = 0;
            done.is |= Done::kForgot;
            break;
        }
        to.packet(h.opcode, words, h.count);
    }
    // (state after the last draw: in the groups' registers already, set again before the next draw)
    for (uint32_t group = 0; group < kGroups; group++) {
        if (own[group].size() != 0) g.set &= ~(1u << group);
    }
    return done;
}

Done appendCpp(pm4::Stream& to, const draw_packets::Draw& d, Groups& g, uint32_t* slots, size_t slot, const Place& place, const How& how) {
    static thread_local pm4::Stream own, apart;
    own.clear();
    apart.clear();
    draw_packets::writeCpp(own, &apart, d);
    return appendCpp(to, own, g, slots, slot, place, how);
}

}  // namespace arcturus::engine::draw_groups
