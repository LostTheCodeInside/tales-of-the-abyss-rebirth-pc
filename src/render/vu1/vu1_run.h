// A VU1 run as the shader's checkers see it (docs/findings/016-vu1-gpu.md): the state it starts from, how it ended and
// what it left, packed into and out of vu1_exec.hlsl's run records, and compared. Used by vu1_gpu_check and by the
// game's PS2X_VU1_GPU=verify (vu1_verify.cpp). Include after ps2_vu1_impl.inl (VU1InterpreterAccess).
#pragma once

#include "vu1_gpu.h"

#include <cstdint>
#include <string>
#include <vector>

namespace vu1gpu
{
    struct Job
    {
        uint64_t record = 0;
        uint64_t image = 0;
        uint32_t maxCycles = 0;
        VU1InterpreterAccess::TraceState state;
        std::vector<uint8_t> data;
    };

    // How a run ended and what it left, from any of the implementations.
    struct Outcome
    {
        uint32_t how = 0; // RESULT_*
        uint32_t error = 0;
        uint64_t cycles = 0;
        uint32_t pc = 0;
        uint32_t vf[128]{};
        uint32_t vi[16]{};
        uint32_t acc[4]{};
        uint32_t q = 0, p = 0, i = 0, r = 0, mac = 0, status = 0, clip = 0;
        std::vector<uint8_t> mem;
        std::vector<std::vector<uint8_t>> packets;
    };

    struct Diff
    {
        bool same = true;
        bool packetsSame = true;
        bool flagsOnly = false; // only MAC, status or clip differ (what the native routines do not keep)
        uint64_t maxUlp = 0;    // over differing VF/ACC/Q/P/I lanes and differing memory words
        std::string text;
    };

    // The record of a run (kRunRecordWords words): its image's pair table starts at word progWord of the program
    // buffer, its VU memory at memByte of the memory buffer, its packet area (outCap bytes) at outByte; endMode is
    // END_COMPILED or END_INTERPRETER.
    void packRun(uint32_t *rec, const Job &job, uint32_t progWord, uint32_t memByte, uint32_t outByte, uint32_t outCap,
                 uint32_t endMode);
    Outcome unpackRun(const uint32_t *rec, const uint32_t *mem, const uint32_t *out);

    // The registers and timing a run left in vu (the runtime's own run of job), into out; memory and packets are the
    // caller's.
    void outcomeOf(Outcome &out, const VU1Interpreter &vu, const Job &job, bool ended);

    Diff compare(const Outcome &a, const Outcome &b);

    // Float distance in units in the last place.
    uint64_t ulps(uint32_t a, uint32_t b);
}
