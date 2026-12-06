#include "grenade_shot_hook.h"

#include <cstddef>
#include <cstdint>
#include <cstring>

#include <sys/mman.h>

#include <entity2/entitysystem.h>
#include <khook/memory.hpp>

#include "customrounds.h"
#include "rounds.h"
#include "schema.h"
#include "vtable_finder.h"

#ifdef _WIN32
#define SERVER_LIB "server.dll"
#else
#define SERVER_LIB "/libserver.so"
#endif

namespace
{
static const char* kSigsTakeDamageOldLinux[] = {
	// Current (AG2+): push rbp; pxor xmm0,xmm0; mov rbp,rsp; ...
	"55 66 0F EF C0 48 89 E5 41 57 41 56 41 55 49 89 FD 31 FF",
	// endbr64-prefixed variant (CET)
	"F3 0F 1E FA 55 66 0F EF C0 48 89 E5 41 57 41 56 41 55 49 89 FD 31 FF",
	// Older / shorter AG2-less frame
	"55 48 89 E5 41 57 41 56 41 55 49 89 FD 31 FF",
	"F3 0F 1E FA 55 48 89 E5 41 57 41 56 41 55 49 89 FD 31 FF",
	nullptr
};

enum : int
{
	DMG_BULLET = 1 << 1,
};

// CTakeDamageInfo::m_bitsDamageType — cs2-dumper / schema 0x4C
static constexpr int32_t kDumpBits = 0x4C;
static int32_t g_bitsOff = kDumpBits;

using TakeDamageOldFn = int64_t (*)(CEntityInstance* pThis, void* pInfo, void* pResult);

static TakeDamageOldFn g_pTrampoline = nullptr;
static void* g_pTarget = nullptr;
static size_t g_stolen = 0;
static uint8_t g_origBytes[32] = {};
static bool g_hooked = false;
static bool g_installFailed = false;
static bool g_delegatedToCss = false;

static size_t StolenFromPrologue(const uint8_t* p)
{
	size_t off = 0;
	if (p[0] == 0xF3 && p[1] == 0x0F && p[2] == 0x1E && p[3] == 0xFA)
		off = 4;

	const uint8_t* q = p + off;
	if (q[0] == 0x55 && q[1] == 0x66 && q[2] == 0x0F && q[3] == 0xEF && q[4] == 0xC0)
		return off + 19;
	if (q[0] == 0x55 && q[1] == 0x48 && q[2] == 0x89 && q[3] == 0xE5)
		return off + 15;
	return 0;
}

static bool IsAlreadyTrampolined(const uint8_t* p)
{
	return (p[0] == 0xFF && p[1] == 0x25) || p[0] == 0xE9;
}

static bool IsPlayerPawnEntity(CEntityInstance* pEnt)
{
	if (!pEnt)
		return false;
	const char* name = pEnt->GetClassname();
	return name && !strcmp(name, "player");
}

static int32_t ReadBits(void* pInfo)
{
	if (!pInfo || g_bitsOff < 0)
		return 0;
	return *reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(pInfo) + g_bitsOff);
}

static int64_t Hook_TakeDamageOld(CEntityInstance* pThis, void* pInfo, void* pResult)
{
	if (Rounds_GetMode() == CRRoundMode::GrenadeShot
		&& pThis && pInfo
		&& IsPlayerPawnEntity(pThis)
		&& (ReadBits(pInfo) & DMG_BULLET))
	{
		return 1;
	}

	return g_pTrampoline(pThis, pInfo, pResult);
}

static bool CreateTrampoline(void* pTarget, size_t stolen)
{
	memcpy(g_origBytes, pTarget, stolen);

	void* page = mmap(nullptr, 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (page == MAP_FAILED)
		return false;

	auto* code = reinterpret_cast<uint8_t*>(page);
	memcpy(code, g_origBytes, stolen);

	code[stolen + 0] = 0xFF;
	code[stolen + 1] = 0x25;
	code[stolen + 2] = 0x00;
	code[stolen + 3] = 0x00;
	code[stolen + 4] = 0x00;
	code[stolen + 5] = 0x00;
	const uint64_t cont = reinterpret_cast<uint64_t>(pTarget) + stolen;
	memcpy(code + stolen + 6, &cont, sizeof(cont));

	g_pTrampoline = reinterpret_cast<TakeDamageOldFn>(code);
	return true;
}

static bool InstallJump(void* pTarget, size_t stolen)
{
	KHook::Memory::SetAccess(pTarget, stolen, KHook::Memory::READ | KHook::Memory::WRITE | KHook::Memory::EXECUTE);

	uint8_t patch[32] = {};
	patch[0] = 0xFF;
	patch[1] = 0x25;
	patch[2] = 0x00;
	patch[3] = 0x00;
	patch[4] = 0x00;
	patch[5] = 0x00;
	const uint64_t dest = reinterpret_cast<uint64_t>(&Hook_TakeDamageOld);
	memcpy(patch + 6, &dest, sizeof(dest));
	for (size_t i = 14; i < stolen; ++i)
		patch[i] = 0x90;

	memcpy(pTarget, patch, stolen);
	KHook::Memory::SetAccess(pTarget, stolen, KHook::Memory::READ | KHook::Memory::EXECUTE);
	return true;
}

static void* ResolveTakeDamageOld()
{
	if (void* p = FindFunctionSignatureAny(SERVER_LIB, ".text", kSigsTakeDamageOldLinux))
		return p;

	// CSS (and others) patch the prologue for OnPlayerTakeDamagePre — byte sig then misses.
	// Resolve via the unique assert string still referenced from inside the function.
	return FindFunctionByStringRef(SERVER_LIB, "CBaseEntity::TakeDamageOld");
}

} // namespace

bool GrenadeShotHook_Install()
{
	if (g_hooked)
		return true;
	if (g_installFailed || g_delegatedToCss)
		return false;

	void* pFunc = ResolveTakeDamageOld();
	if (!pFunc)
	{
		Warning("[CR] TakeDamageOld not found — GrenadeShot bullet block relies on CSS OnPlayerTakeDamagePre\n");
		g_installFailed = true;
		return false;
	}

	auto* bytes = reinterpret_cast<const uint8_t*>(pFunc);
	if (IsAlreadyTrampolined(bytes))
	{
		// Typical when CounterStrikeSharp already owns TakeDamageOld.
		CR_Log("TakeDamageOld @ %p already trampolined — MM bullet block skipped (use CSS listener)", pFunc);
		g_delegatedToCss = true;
		return false;
	}

	const size_t stolen = StolenFromPrologue(bytes);
	if (stolen < 14 || stolen > sizeof(g_origBytes))
	{
		Warning("[CR] TakeDamageOld prologue not recognized @ %p — refusing to hook (CSS listener still OK)\n", pFunc);
		g_installFailed = true;
		return false;
	}

	const int32_t schemaBits = Schema_GetOffset("CTakeDamageInfo", "m_bitsDamageType");
	g_bitsOff = schemaBits >= 0 ? schemaBits : kDumpBits;

	g_pTarget = pFunc;
	g_stolen = stolen;

	if (!CreateTrampoline(pFunc, stolen))
	{
		Warning("[CR] GrenadeShot trampoline alloc failed\n");
		g_installFailed = true;
		g_pTarget = nullptr;
		return false;
	}

	if (!InstallJump(pFunc, stolen))
	{
		Warning("[CR] GrenadeShot jump install failed\n");
		g_installFailed = true;
		if (g_pTrampoline)
		{
			munmap(reinterpret_cast<void*>(g_pTrampoline), 4096);
			g_pTrampoline = nullptr;
		}
		g_pTarget = nullptr;
		return false;
	}

	g_hooked = true;
	CR_Log("GrenadeShot TakeDamageOld hooked @ %p stolen=%zu bitsOff=%d", pFunc, stolen, g_bitsOff);
	return true;
}

void GrenadeShotHook_Uninstall()
{
	if (!g_hooked || !g_pTarget)
		return;

	KHook::Memory::SetAccess(g_pTarget, g_stolen, KHook::Memory::READ | KHook::Memory::WRITE | KHook::Memory::EXECUTE);
	memcpy(g_pTarget, g_origBytes, g_stolen);
	KHook::Memory::SetAccess(g_pTarget, g_stolen, KHook::Memory::READ | KHook::Memory::EXECUTE);

	if (g_pTrampoline)
	{
		munmap(reinterpret_cast<void*>(g_pTrampoline), 4096);
		g_pTrampoline = nullptr;
	}

	g_pTarget = nullptr;
	g_stolen = 0;
	g_hooked = false;
	CR_Log("GrenadeShot TakeDamageOld unhooked");
}

bool GrenadeShotHook_IsInstalled()
{
	return g_hooked;
}

bool GrenadeShotHook_IsDelegated()
{
	return g_delegatedToCss;
}
