// What the CPU hands the VU1 compute shader and gets back (docs/findings/016-vu1-gpu.md), shared by vu1_gpu.cpp and
// the shader: the decoded program (8 words a pair) and one record of kRunWords words per run.
#ifndef VU1_LAYOUT_HLSLI
#define VU1_LAYOUT_HLSLI

// ---- Decoded pair: 8 words, written by vu1_gpu.cpp from the runtime's own decoder (decodeInstructionPair).
// w0 lower word, w1 upper word.
// w2: upper VF reads 0 and 1 (bits 0-8, 9-17: register in bits 0-4, lanes in 5-8, x = 8), lower VF read 0 (18-26).
// w3: lower VF read 1 (0-8), upper VF write (9-17), lower VF write (18-26), 27 lower write suppressed (the upper
//     writes the same register), 28 I bit, 29 E bit, 30 D bit, 31 T bit.
// w4: VI read mask (0-15), VI write mask (16-31).
// w5: ACC read lanes (0-3), ACC write lanes (4-7), upper VF latency (8-13), lower VF latency (14-19), VI latency
//     (20-25), lower pipeline (26-28), 29 WAITQ, 30 WAITP, 31 the next branch reads the VI written here as it was.
// w6: lower kind (0-7), upper kind (8-11), upper second operand (12-14), upper destination (15-16), ITOF/FTOI shift
//     (17-20), 21 product-sum (sticky flags of the product), 22 reserved instruction.
#define kPairWords 8u

#define kPipeNone 0u
#define kPipeFmac 1u
#define kPipeLsu 2u
#define kPipeFdiv 3u
#define kPipeEfu 4u
#define kPipeIalu 5u
#define kPipeBranch 6u
#define kPipeXgkick 7u

#define UK_NOP 0u
#define UK_ADD 1u
#define UK_SUB 2u
#define UK_MUL 3u
#define UK_MADD 4u
#define UK_MSUB 5u
#define UK_MAX 6u
#define UK_MIN 7u
#define UK_OPMSUB 8u
#define UK_OPMULA 9u
#define UK_ITOF 10u
#define UK_FTOI 11u
#define UK_ABS 12u
#define UK_CLIP 13u
#define UK_RESERVED 15u

#define US_BC0 0u // vt.x .. vt.w broadcast: 0-3
#define US_VT 4u
#define US_Q 5u
#define US_I 6u

#define UD_FD 0u
#define UD_ACC 1u
#define UD_FT 2u

#define LK_NOP 0u
#define LK_LQ 1u
#define LK_SQ 2u
#define LK_ILW 3u
#define LK_ISW 4u
#define LK_IADDIU 5u
#define LK_ISUBIU 6u
#define LK_FCEQ 7u
#define LK_FCSET 8u
#define LK_FCAND 9u
#define LK_FCOR 10u
#define LK_FSEQ 11u
#define LK_FSSET 12u
#define LK_FSAND 13u
#define LK_FSOR 14u
#define LK_FMEQ 15u
#define LK_FMAND 16u
#define LK_FMOR 17u
#define LK_FCGET 18u
#define LK_B 19u
#define LK_BAL 20u
#define LK_JR 21u
#define LK_JALR 22u
#define LK_IBEQ 23u
#define LK_IBNE 24u
#define LK_IBLTZ 25u
#define LK_IBGTZ 26u
#define LK_IBLEZ 27u
#define LK_IBGEZ 28u
#define LK_IADD 29u
#define LK_ISUB 30u
#define LK_IADDI 31u
#define LK_IAND 32u
#define LK_IOR 33u
#define LK_MOVE 34u
#define LK_MR32 35u
#define LK_LQI 36u
#define LK_SQI 37u
#define LK_LQD 38u
#define LK_SQD 39u
#define LK_DIV 40u
#define LK_SQRT 41u
#define LK_RSQRT 42u
#define LK_WAITQ 43u
#define LK_MTIR 44u
#define LK_MFIR 45u
#define LK_ILWR 46u
#define LK_ISWR 47u
#define LK_RNEXT 48u
#define LK_RGET 49u
#define LK_RINIT 50u
#define LK_RXOR 51u
#define LK_MFP 52u
#define LK_XTOP 53u
#define LK_XITOP 54u
#define LK_XGKICK 55u
#define LK_ESADD 56u
#define LK_ERSADD 57u
#define LK_ELENG 58u
#define LK_ERLENG 59u
#define LK_EATANXY 60u
#define LK_EATANXZ 61u
#define LK_ESUM 62u
#define LK_ERSQRT 63u
#define LK_ESQRT 64u
#define LK_ESIN 65u
#define LK_ERCPR 66u
#define LK_WAITP 67u
#define LK_EATAN 68u
#define LK_EEXP 69u
#define LK_RESERVED 255u

// ---- Run record: kRunWords words a run. In: the state the run starts from (the runtime's TraceState), cycles
// relative to kCycleBase at the start; out: the state it ends in, its packets and how it ended.
#define kRunWords 512u
#define kCycleBase 256u
#define kMaxFlagEntries 8u
#define kFlagWords 7u
#define kMaxPackets 48u

#define RS_VF 0u
#define RS_VF_READY 128u
#define RS_VI 256u
#define RS_VI_READY 272u
#define RS_ACC 288u
#define RS_ACC_READY 292u
#define RS_Q 296u
#define RS_P 297u
#define RS_I 298u
#define RS_R 299u
#define RS_PC 300u
#define RS_MAC 301u
#define RS_CLIP 302u
#define RS_STATUS 303u
#define RS_TOP 304u
#define RS_ITOP 305u
#define RS_BRANCH_PENDING 306u
#define RS_BRANCH_TARGET 307u
#define RS_BRANCH_DELAY 308u
#define RS_EBIT 309u
#define RS_HALT_AFTER_DS 310u
#define RS_DBIT_ENABLED 311u
#define RS_TBIT_ENABLED 312u
#define RS_STOPPED_D 313u
#define RS_STOPPED_T 314u
#define RS_PENDING_HALT_D 315u
#define RS_PENDING_HALT_T 316u
#define RS_FDIV_VALID 317u
#define RS_FDIV_READY 318u
#define RS_FDIV_VALUE 319u
#define RS_FDIV_DI 320u
#define RS_EFU_VALID 321u // 2
#define RS_EFU_READY 323u // 2
#define RS_EFU_VALUE 325u // 2
#define RS_EFU_RES_READY 327u
#define RS_WORKING_CLIP 328u
#define RS_VIB_VALID 329u
#define RS_VIB_REG 330u
#define RS_VIB_VALUE 331u
#define RS_FLAG_COUNT 332u
#define RS_FLAGS 333u // kMaxFlagEntries x kFlagWords: ready, issue, mac, status, extra, clip, writes
#define RS_CYCLE 389u
#define RS_BUDGET 390u
#define RS_PROG 391u // first word of the image's decoded pairs in the program buffer
#define RS_MEM 392u // byte offset of the run's 16 KB of VU memory
#define RS_OUT 393u // byte offset of the run's packet area
#define RS_OUT_CAP 394u // its size in bytes
#define RS_RESULT 395u
#define RS_ERROR 396u
#define RS_PACKETS 397u
#define RS_OUT_USED 398u
#define RS_XG_ACTIVE 399u
#define RS_END_MODE 400u // END_COMPILED or END_INTERPRETER: how the end of the program is timed
// Loop kernels (vu1_skin.hlsli): a run stops before a loop a kernel takes (RESULT_KERNEL), the kernel runs the loop one
// vertex a thread and hands the run back (RESULT_RUNNING), the interpreter goes on from the record (RS_RESUME).
#define RS_RESUME 401u           // the record holds a run under way: its packets and pipelines are carried on
#define RS_REG_READY_MAX 402u    // the latest register ready cycle (the interpreter's end waits for it)
#define RS_KERNEL_PC 403u        // in: the pc of the image's loop the kernel takes, 0 for none
#define RS_KERNEL_SKIP 404u      // the kernel declined the loop, the interpreter runs it for the rest of the run; why:
                                 // 1 a record, 4 a bone row in reach of the loop's stores before it is read
#define RS_PACKET_TABLE 416u // kMaxPackets x (offset in the packet area, bytes)

#define FW_MAC 1u
#define FW_STATUS 2u
#define FW_STICKY 4u
#define FW_CLIP 8u

#define RESULT_RUNNING 0u
#define RESULT_ENDED 1u
#define RESULT_BUDGET 2u
#define RESULT_ERROR 3u
#define RESULT_KERNEL 4u // stopped before a loop for its kernel (RS_KERNEL_PC)

// Params.flags (the dispatch's push constants)
#define PARAM_KERNELS 1u // runs stop before kernel loops (else the interpreter runs them)

// At the end of a program the compiled code (runFast) finishes an XGKICK in flight and commits the flags and P at once,
// and only a DIV in flight still takes cycles; the interpreter (flushPipelines) lets every pipeline run out, the
// register writes included, cycle by cycle.
#define END_COMPILED 0u
#define END_INTERPRETER 1u

#define ERR_RESERVED 1u // a reserved instruction (RS_ERROR: 1 | pc << 8)
#define ERR_FLAG_FULL 2u
#define ERR_EFU_FULL 3u
#define ERR_GIF_FORMAT 4u
#define ERR_OUT_FULL 5u // more packet bytes than RS_OUT_CAP or packets than kMaxPackets
#define ERR_PACKET_SIZE 6u // a packet larger than the runtime's 64 KB XGKICK buffer
#define ERR_OUTSIDE_IMAGE 7u // an image compiled ahead (vu1_image.hlsli) reached a pc past its code

#endif
