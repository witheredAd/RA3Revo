#pragma once
#include <cstdint>

// Verified static addresses for Command & Conquer: Red Alert 3 (ra3_1.12.game)
// PE ImageBase = 0x00400000, DYNAMIC_BASE = False, LAA = True
// PE TimeDateStamp = 0x4A53BB67, SizeOfImage = 0x0093B000

namespace ra3 {

constexpr uint32_t EXPECTED_IMAGE_BASE = 0x00400000u;
constexpr uint32_t EXPECTED_TIMESTAMP  = 0x4A53BB67u;
constexpr uint32_t EXPECTED_IMAGE_SIZE = 0x0093B000u;

// Global singleton pointers
constexpr uintptr_t PTR_TheGameEngine       = 0x00CE2F8Cu;
constexpr uintptr_t PTR_TheGameLogic        = 0x00CD8CE4u;
constexpr uintptr_t PTR_TheGameClient       = 0x00CDB750u;
constexpr uintptr_t PTR_TheDisplay          = 0x00CDB71Cu;
constexpr uintptr_t PTR_TheAptPlayer        = 0x00CEBD54u;
constexpr uintptr_t PTR_TheAudio            = 0x00CDD308u;
constexpr uintptr_t PTR_ThePartitionManager = 0x00CE2F9Cu;
constexpr uintptr_t PTR_TheShroudManager    = 0x00CE2FA0u;
constexpr uintptr_t PTR_TheCollisionManager = 0x00CE2FA4u;
constexpr uintptr_t PTR_TheAI               = 0x00CE8908u;
constexpr uintptr_t PTR_ThePathfindSystem   = 0x00CE3E30u;
constexpr uintptr_t PTR_ThePathfindSettings = 0x00CE3E2Cu;
constexpr uintptr_t PTR_TheScriptEngine     = 0x00CDD190u;
constexpr uintptr_t PTR_TheLuaScriptEngine  = 0x00CDD17Cu;
constexpr uintptr_t PTR_TheFXParticleMgr    = 0x00CE3F04u;
constexpr uintptr_t PTR_ThePlayerList       = 0x00CE8C9Cu;

// GameLogic field offsets
constexpr size_t OFF_GameLogic_Frame        = 0x50;
constexpr size_t OFF_GameLogic_UpdateLists  = 0xDC;

// PathfindSystem / PathQueue offsets
constexpr size_t OFF_PathSys_QueueMgr       = 0x2C;
constexpr size_t OFF_PathQ_DoneThisFrame    = 0x18;
constexpr size_t OFF_PathQ_Q1Head           = 0x824;
constexpr size_t OFF_PathQ_Q1Tail           = 0x828;
constexpr size_t OFF_PathQ_Q2Head           = 0x102C;
constexpr size_t OFF_PathQ_Q2Tail           = 0x1030;
constexpr size_t OFF_PathSettings_MaxCells  = 0x04;

// PlayerList / Player / AISkirmishPlayer / Team offsets
constexpr size_t OFF_PlayerList_Players     = 0x30;  // Player* m_players[20]
constexpr size_t OFF_Player_NameAsciiPtr    = 0x18;  // AsciiString m_name (const char* at +0)
constexpr size_t OFF_Player_AIPlayer        = 0x8C;  // AIPlayer*
constexpr size_t OFF_Player_SkirmishAI      = 0x90;  // AISkirmishPlayer*
constexpr size_t OFF_SkirmishAI_TargetMgr   = 0x04;  // embedded AITargetMgr (0x8a2e40)
constexpr size_t OFF_SkirmishAI_OwnerPlayer = 0x8A8; // Player*
constexpr size_t OFF_SkirmishAI_Disabled    = 0x8B4; // uint8_t
constexpr size_t OFF_Team_HasScriptConds    = 0x18;  // uint8_t
constexpr size_t OFF_Team_CondActiveFlags   = 0x34;  // uint8_t[32]

// Static .rdata vtable slots
constexpr uintptr_t VTSLOT_GameEngine_Update_1     = 0x00BEB61Cu;
constexpr uintptr_t VTSLOT_GameEngine_Update_2     = 0x00C0D64Cu;
constexpr uintptr_t FN_GameEngine_Update           = 0x00626620u;

constexpr uintptr_t VTSLOT_GameLogic_Update_1      = 0x00BE9E20u;
constexpr uintptr_t VTSLOT_GameLogic_Update_2      = 0x00BEB664u;
constexpr uintptr_t FN_GameLogic_Update            = 0x004F81F0u;

constexpr uintptr_t VTSLOT_PartitionMgr_Update     = 0x00C6AFACu;
constexpr uintptr_t FN_PartitionMgr_Update         = 0x00995250u;

constexpr uintptr_t VTSLOT_CollisionMgr_Update     = 0x00C6B050u;
constexpr uintptr_t FN_CollisionMgr_Update         = 0x00999000u;

constexpr uintptr_t VTSLOT_ShroudMgr_Update        = 0x00C6AF10u;
constexpr uintptr_t FN_ShroudMgr_Update            = 0x009938E0u;

constexpr uintptr_t VTSLOT_TheAI_Update            = 0x00C58358u;
constexpr uintptr_t FN_TheAI_Update                = 0x007EF530u;

constexpr uintptr_t VTSLOT_Pathfind_Update         = 0x00C18E34u;
constexpr uintptr_t FN_Pathfind_Update             = 0x006B4F90u;

constexpr uintptr_t VTSLOT_ScriptEngine_Update     = 0x00C08624u;
constexpr uintptr_t FN_ScriptEngine_Update         = 0x005AF510u;

// Player / AIPlayer / AISkirmishPlayer sub-manager vtable slots
constexpr uintptr_t VTSLOT_AIPlayer_Update         = 0x00C5A05Cu;
constexpr uintptr_t FN_AIPlayer_Update             = 0x0082FAF0u;

constexpr uintptr_t VTSLOT_AIBuildMgr_Update       = 0x00C60AF0u;
constexpr uintptr_t FN_AIBuildMgr_Update           = 0x008D7920u;

constexpr uintptr_t VTSLOT_AIStrategyMgr_Update    = 0x00C5FD90u;
constexpr uintptr_t FN_AIStrategyMgr_Update        = 0x008D1020u;

constexpr uintptr_t VTSLOT_AIEconomyMgr_Update     = 0x00C60B3Cu;
constexpr uintptr_t FN_AIEconomyMgr_Update         = 0x008823C0u;

constexpr uintptr_t VTSLOT_AIEmergMgr_Update       = 0x00C5F1ECu;
constexpr uintptr_t FN_AIEmergMgr_Update           = 0x008D17F0u;

// Call-Site Hook Addresses (all verified zero-overlap with Corona DLLs)
constexpr uintptr_t SITE_UpdateModule_Call         = 0x004F87DCu;
constexpr uintptr_t SITE_PlayerList_PlayerUpd      = 0x00859E32u;
constexpr uintptr_t FN_Player_Update               = 0x00859D50u;

// Inside Player::update (0x00859D50) — FULL coverage so 0% of P2 can hide!
constexpr uintptr_t SITE_Player_TeamList1          = 0x00859D6Du; // call 0x852fd0 (0 args)
constexpr uintptr_t SITE_Player_8CC130             = 0x00859D7Cu; // call 0x8cc130 (0 args)
constexpr uintptr_t SITE_Player_849940             = 0x00859D96u; // call 0x849940 (0 args)
constexpr uintptr_t SITE_Player_TeamList2          = 0x00859DA1u; // call 0x852fd0 (0 args)
constexpr uintptr_t SITE_Player_859690             = 0x00859DD2u; // call 0x859690 (0 args)
constexpr uintptr_t SITE_Player_ShroudShare_Jmp    = 0x00859DFCu; // jmp  0x83bee0 (0 args, tail-jmp E9!)
constexpr uintptr_t FN_Player_TeamList             = 0x00852FD0u;
constexpr uintptr_t FN_Player_8CC130               = 0x008CC130u;
constexpr uintptr_t FN_Player_849940               = 0x00849940u;
constexpr uintptr_t FN_Player_859690               = 0x00859690u;
constexpr uintptr_t FN_Player_ShroudShare          = 0x0083BEE0u;

// Inside TeamList::update (0x00852FD0)
constexpr uintptr_t SITE_TeamList_TeamUpd          = 0x008530C4u; // call 0x842d90 (0 args)
constexpr uintptr_t SITE_TeamList_MicroMgr         = 0x008530D0u; // call 0x8d98d0 (1 arg: Team*)
constexpr uintptr_t FN_Team_Update                 = 0x00842D90u;
constexpr uintptr_t FN_Team_MicroMgr               = 0x008D98D0u;

// Inside AISkirmishPlayer::update (0x008CC130)
constexpr uintptr_t SITE_AI_TargetMgr_8A2E40       = 0x008CC13Au; // call 0x8a2e40 (1 arg)
constexpr uintptr_t FN_AI_TargetMgr_8A2E40         = 0x008A2E40u;
constexpr uintptr_t SITE_AI_EnemyScan_8A9A00       = 0x008CC213u; // call 0x8a9a00 (0 args)
constexpr uintptr_t FN_AI_EnemyScan_8A9A00         = 0x008A9A00u;

// Inside AIBuildMgr::update (0x008D7920) — full spike X-Ray for 35.8ms spike!
constexpr uintptr_t SITE_AIBuild_887F70            = 0x008D7989u; // 0 args
constexpr uintptr_t FN_AIBuild_887F70              = 0x00887F70u;
constexpr uintptr_t SITE_AIBuild_8A3480            = 0x008D7A50u; // 1 arg
constexpr uintptr_t FN_AIBuild_8A3480              = 0x008A3480u;
constexpr uintptr_t SITE_AIBuild_894D10            = 0x008D7A58u; // 1 arg
constexpr uintptr_t FN_AIBuild_894D10              = 0x00894D10u;
constexpr uintptr_t SITE_AIBuild_8C4FB0            = 0x008D7ACEu; // 1 arg
constexpr uintptr_t FN_AIBuild_8C4FB0              = 0x008C4FB0u;
constexpr uintptr_t SITE_AIBuild_88DFA0            = 0x008D7B0Du; // 0 args
constexpr uintptr_t FN_AIBuild_88DFA0              = 0x0088DFA0u;
constexpr uintptr_t SITE_AIBuild_8C5490            = 0x008D7C58u; // 6 args (ret 0x18)
constexpr uintptr_t FN_AIBuild_8C5490              = 0x008C5490u;
constexpr uintptr_t SITE_AIBuild_8D5BB0            = 0x008D7DA2u; // 4 args (ret 0x10)
constexpr uintptr_t FN_AIBuild_8D5BB0              = 0x008D5BB0u;

// Predicates
constexpr uintptr_t FN_ScriptEngine_IsPaused       = 0x005570D0u;
constexpr uintptr_t FN_Player_IsDefeated           = 0x00838E60u;

// Hardcoded Queue-2 repath cap imm8 at 0x006B4738 (default 0x02)
constexpr uintptr_t ADDR_Pathfind_Q2Cap_Imm8       = 0x006B4738u;

// Runtime vtable slot byte offsets
constexpr size_t VTOFF_Subsystem_Update            = 0x14;
constexpr size_t VTOFF_Display_Update              = 0x10C;

} // namespace ra3
