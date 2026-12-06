#include "rounds.h"

#include <cctype>
#include <cstdlib>
#include <cstring>

#include <edict.h>
#include <entity2/entitysystem.h>
#include <entityhandle.h>
#include <tier1/utlvector.h>

#include "customrounds.h"
#include "entity_utils.h"
#include "grenade_shot_hook.h"
#include "players.h"
#include "schema.h"
#include "sound_hook.h"
#include "vtable_finder.h"

#include <tier1/convar.h>

#ifdef _WIN32
#define SERVER_LIB "server.dll"
#else
#define SERVER_LIB "/libserver.so"
#endif

static CRRoundMode g_RoundMode = CRRoundMode::None;
static float g_flNextOneBulletTick = 0.0f;
static float g_flNextDecoyFightTick = 0.0f;
static float g_flNextGrenadeShot[CR_MAXPLAYERS] = {};
static float g_flDecoyRefillAt[CR_MAXPLAYERS] = {};
static int32_t g_nLastClip[CR_MAXPLAYERS];
static uint32_t g_nLastWeaponIndex[CR_MAXPLAYERS];
static int g_nGrenadeBag[4] = {0, 1, 2, 3};
static int g_nGrenadeBagLeft = 0;

static constexpr int kOneBulletReserve = 120;
static constexpr float kOneBulletInterval = 0.05f;
static constexpr float kDecoyFightInterval = 0.25f;
// После броска ждём конец throw-анимации, иначе SelectItem глотается m_flNextAttack.
static constexpr float kDecoyRefillDelay = 0.35f;
static constexpr int kMaxWeaponsPerPlayer = 16;
static constexpr int kDecoyAmmoIndex = 17; // CS2Fixes AMMO_OFFSET_DECOY
static constexpr uint16_t kDecoyAmmoStock = 32;
// Ниже этого — срочно долить, иначе entity снесётся на следующем броске.
static constexpr uint16_t kDecoyAmmoLowWater = 8;
// Only suppress duplicate weapon_fire in the same tick window — not weapon cycle time.
static constexpr float kGrenadeShotDebounce = 0.05f;
static constexpr float kGrenadeThrowSpeed = 900.f;

#ifdef _WIN32
static constexpr int kSelectItemVtableIndex = 30;
static constexpr int kDropWeaponVtableIndex = 28;
static constexpr int kGiveNamedItemVtableIndex = 23;
#else
static constexpr int kSelectItemVtableIndex = 31;
static constexpr int kDropWeaponVtableIndex = 29;
// CSS gamedata CCSPlayer_ItemServices_GiveNamedItem (thunk → worker with zeroed pads).
static constexpr int kGiveNamedItemVtableIndex = 24;
#endif

// Signature GiveNamedItem = worker (6 args). Prefer vtable thunk (this, name) — sig часто ломается.
using GiveNamedItemFn = CEntityInstance* (*)(void* pItemServices, const char* pchName,
	void* a3, void* a4, void* a5, void* a6);
using GiveNamedItemVFn = CEntityInstance* (*)(void* pItemServices, const char* pchName);
using EquipWeaponFn = void (*)(void* pWeaponServices, CEntityInstance* pWeapon);
using SelectItemFn = void (*)(void* pWeaponServices, CEntityInstance* pWeapon, int unk);
using DropWeaponVFn = void (*)(void* pWeaponServices, CEntityInstance* pWeapon, void* pTarget, void* pVelocity);
using RemovePlayerItemFn = void (*)(CEntityInstance* pPawn, CEntityInstance* pWeapon);

static GiveNamedItemFn g_fnGiveNamedItem = nullptr;
static EquipWeaponFn g_fnEquipWeapon = nullptr;
static RemovePlayerItemFn g_fnRemovePlayerItem = nullptr;
static bool g_bWeaponFnsResolved = false;

static const char* kSigsGiveNamedItem[] = {
	// CSS current worker
	"55 48 89 E5 41 57 41 56 41 55 41 54 53 48 81 EC ? ? ? ? 48 89 BD ? ? ? ? 89 95 ? ? ? ? 48 89 8D ? ? ? ? 44 89 85",
	"F3 0F 1E FA 55 48 89 E5 41 57 41 56 41 55 41 54 53 48 81 EC ? ? ? ? 48 89 BD ? ? ? ? 89 95 ? ? ? ? 48 89 8D ? ? ? ? 44 89 85",
	// shorter stem (worker prologue only)
	"55 48 89 E5 41 57 41 56 41 55 41 54 53 48 81 EC ? ? ? ? 48 89 BD",
	nullptr
};

static const char* kSigsEquipWeapon[] = {
	"55 48 89 E5 41 55 41 54 49 89 FC 53 48 89 F3 48 83 EC ? 48 8B 77",
	"F3 0F 1E FA 55 48 89 E5 41 55 41 54 49 89 FC 53 48 89 F3 48 83 EC ? 48 8B 77",
	nullptr
};

static const char* kSigsRemovePlayerItem[] = {
	"55 48 89 E5 41 54 49 89 FC 53 48 89 F3 E8 ? ? ? ? 48 39 C3",
	"F3 0F 1E FA 55 48 89 E5 41 54 49 89 FC 53 48 89 F3 E8 ? ? ? ? 48 39 C3",
	nullptr
};

static void ResetGrenadeShotPlayerState()
{
	std::memset(g_flNextGrenadeShot, 0, sizeof(g_flNextGrenadeShot));
	for (int i = 0; i < CR_MAXPLAYERS; ++i)
	{
		g_nLastClip[i] = -1;
		g_nLastWeaponIndex[i] = 0;
	}
	g_nGrenadeBagLeft = 0;
}

static void ResetDecoyFightPlayerState()
{
	std::memset(g_flDecoyRefillAt, 0, sizeof(g_flDecoyRefillAt));
	g_flNextDecoyFightTick = 0.0f;
}

static void ResolveWeaponFns();
static void ApplyDecoyFightCvars();
static void ApplyDecoyFightToAll(bool forceGive);

static void ResolveWeaponFns()
{
	if (g_bWeaponFnsResolved)
		return;
	g_bWeaponFnsResolved = true;

	g_fnGiveNamedItem = reinterpret_cast<GiveNamedItemFn>(
		FindFunctionSignatureAny(SERVER_LIB, ".text", kSigsGiveNamedItem));
	g_fnEquipWeapon = reinterpret_cast<EquipWeaponFn>(
		FindFunctionSignatureAny(SERVER_LIB, ".text", kSigsEquipWeapon));
	g_fnRemovePlayerItem = reinterpret_cast<RemovePlayerItemFn>(
		FindFunctionSignatureAny(SERVER_LIB, ".text", kSigsRemovePlayerItem));

	CR_Log("DecoyFight fns: GiveNamedItemSig=%p EquipWeapon=%p RemovePlayerItem=%p (Give also via vtable %d)",
		reinterpret_cast<void*>(g_fnGiveNamedItem),
		reinterpret_cast<void*>(g_fnEquipWeapon),
		reinterpret_cast<void*>(g_fnRemovePlayerItem),
		kGiveNamedItemVtableIndex);
}

void Rounds_SetMode(CRRoundMode mode)
{
	// GrenadeShot / DecoyFight — на переработку; принудительно гасим.
	if (mode == CRRoundMode::GrenadeShot || mode == CRRoundMode::DecoyFight)
	{
		CR_Log("round mode %d disabled pending rework", static_cast<int>(mode));
		mode = CRRoundMode::None;
	}

	if (g_RoundMode == mode)
		return;

	const CRRoundMode prev = g_RoundMode;
	g_RoundMode = mode;
	SoundHook_SetMuted(mode == CRRoundMode::NoSound);
	if (prev == CRRoundMode::GrenadeShot)
	{
		ResetGrenadeShotPlayerState();
		GrenadeShotHook_Uninstall();
	}
	if (prev == CRRoundMode::DecoyFight)
		ResetDecoyFightPlayerState();
	CR_Log("round mode -> %d", static_cast<int>(mode));
}

CRRoundMode Rounds_GetMode()
{
	return g_RoundMode;
}

void Rounds_OnStartupServer()
{
	g_RoundMode = CRRoundMode::None;
	g_flNextOneBulletTick = 0.0f;
	ResetGrenadeShotPlayerState();
	ResetDecoyFightPlayerState();
	SoundHook_SetMuted(false);
	GrenadeShotHook_Uninstall();
}

static bool IsExcludedWeapon(const char* designerName)
{
	if (!designerName || !*designerName)
		return true;

	static const char* kExcluded[] = {
		"weapon_knife",
		"weapon_knife_t",
		"weapon_bayonet",
		"weapon_fists",
		"weapon_hegrenade",
		"weapon_flashbang",
		"weapon_smokegrenade",
		"weapon_molotov",
		"weapon_incgrenade",
		"weapon_decoy",
		"weapon_taser",
		"weapon_healthshot",
		"weapon_c4",
		nullptr,
	};

	for (const char** p = kExcluded; *p; ++p)
	{
		if (!strcmp(designerName, *p))
			return true;
	}

	return strncmp(designerName, "weapon_knife", 12) == 0;
}

static void* GetWeaponServices(CEntityInstance* pPawn)
{
	return Schema_Get<void*>(pPawn, "CBasePlayerPawn", "m_pWeaponServices");
}

static CEntityInstance* HandleToEntity(const CEntityHandle& h)
{
	if (!g_pGameEntitySystem)
		return nullptr;
	return g_pGameEntitySystem->GetEntityInstance(h);
}

static const char* GetDesignerName(CEntityInstance* pEnt)
{
	if (!pEnt)
		return nullptr;
	return pEnt->GetClassname();
}

static void WriteOneBulletReserve(CEntityInstance* pWeapon, void* pWeaponServices)
{
	if (!pWeapon)
		return;

	int32_t reserveOff = Schema_GetOffset("CBasePlayerWeapon", "m_pReserveAmmo");
	if (reserveOff < 0)
		return;

	// m_pReserveAmmo is int32[2] embedded in the weapon — not a pointer.
	int32_t* pReserve = reinterpret_cast<int32_t*>(
		reinterpret_cast<uint8_t*>(pWeapon) + reserveOff);

	if (pReserve[0] >= kOneBulletReserve)
		return;

	pReserve[0] = kOneBulletReserve;

	int16_t ammoType = Schema_Get<int16_t>(pWeapon, "CBasePlayerWeapon", "m_iPrimaryAmmoType", -1);
	if (ammoType < 0)
		ammoType = Schema_Get<int16_t>(pWeapon, "CBasePlayerWeapon", "m_nPrimaryAmmoType", -1);
	if (ammoType >= 0 && ammoType < 2)
		pReserve[ammoType] = kOneBulletReserve;

	if (ammoType >= 0 && pWeaponServices)
	{
		int32_t ammoOff = Schema_GetOffset("CPlayer_WeaponServices", "m_iAmmo");
		// m_iAmmo is an embedded uint16[] — not a pointer.
		if (ammoOff >= 0 && ammoType >= 0 && ammoType < 32)
		{
			auto* pAmmo = reinterpret_cast<uint16_t*>(
				reinterpret_cast<uint8_t*>(pWeaponServices) + ammoOff);
			pAmmo[ammoType] = static_cast<uint16_t>(kOneBulletReserve);
		}
	}

	Schema_NetworkStateChanged(pWeapon, reserveOff);
}

// После выстрела clip=0 — не трогаем, игрок перезаряжается вручную.
// Запас всегда подпитываем (бесконечные обоймы).
static void MaintainOneBulletWeapon(CEntityInstance* pWeapon, void* pWeaponServices, bool bAfterReload)
{
	const char* name = GetDesignerName(pWeapon);
	if (IsExcludedWeapon(name))
		return;

	int32_t clip = Schema_Get<int32_t>(pWeapon, "CBasePlayerWeapon", "m_iClip1", -1);
	if (clip < 0)
		return;

	if (bAfterReload)
	{
		if (clip != 1)
			Schema_SetNetworked<int32_t>(pWeapon, "CBasePlayerWeapon", "m_iClip1", 1);
	}
	else if (clip > 1)
	{
		// Купил полный магазин — оставляем 1 патрон до первого выстрела.
		Schema_SetNetworked<int32_t>(pWeapon, "CBasePlayerWeapon", "m_iClip1", 1);
	}

	WriteOneBulletReserve(pWeapon, pWeaponServices);
}

static void ApplyOneBulletToPlayer(int iSlot, bool bAfterReload)
{
	CEntityInstance* pPawn = GetPawnBySlot(iSlot);
	if (!pPawn || !IsPlayerAlive(iSlot))
		return;

	void* pWs = GetWeaponServices(pPawn);
	if (!pWs)
		return;

	int32_t weaponsOff = Schema_GetOffset("CPlayer_WeaponServices", "m_hMyWeapons");
	if (weaponsOff < 0)
		return;

	auto* pWeapons = reinterpret_cast<CUtlVector<CEntityHandle>*>(
		reinterpret_cast<uint8_t*>(pWs) + weaponsOff);
	if (!pWeapons)
		return;

	const int weaponCount = pWeapons->Count();
	if (weaponCount <= 0)
		return;

	const int limit = weaponCount < kMaxWeaponsPerPlayer ? weaponCount : kMaxWeaponsPerPlayer;
	for (int i = 0; i < limit; i++)
	{
		CEntityInstance* pWeapon = HandleToEntity((*pWeapons)[i]);
		if (pWeapon)
			MaintainOneBulletWeapon(pWeapon, pWs, bAfterReload);
	}
}

static void* GetItemServices(CEntityInstance* pPawn)
{
	return Schema_Get<void*>(pPawn, "CBasePlayerPawn", "m_pItemServices");
}

static bool ContainsFold(const char* hay, const char* needle)
{
	if (!hay || !needle || !*needle)
		return false;
	for (const char* h = hay; *h; ++h)
	{
		const char* a = h;
		const char* b = needle;
		while (*a && *b)
		{
			const unsigned char ca = static_cast<unsigned char>(*a);
			const unsigned char cb = static_cast<unsigned char>(*b);
			const char la = static_cast<char>(tolower(ca));
			const char lb = static_cast<char>(tolower(cb));
			if (la != lb)
				break;
			++a;
			++b;
		}
		if (!*b)
			return true;
	}
	return false;
}

static bool IsDecoyDesignerName(const char* name)
{
	// GetClassname = m_designerName: weapon_decoy / CDecoyGrenade — только fold.
	return ContainsFold(name, "decoy");
}

/// Только явно запрещённое. Пустое имя / неизвестное — НЕ трогаем (свежий Give).
static bool IsDecoyFightDisallowedWeapon(const char* name)
{
	if (!name || !*name)
		return false;
	if (IsDecoyDesignerName(name))
		return false;
	if (ContainsFold(name, "knife") || ContainsFold(name, "bayonet") || ContainsFold(name, "fists"))
		return true;
	if (ContainsFold(name, "healthshot") || ContainsFold(name, "taser") || ContainsFold(name, "c4"))
		return true;
	// Любой другой weapon_* (пушки/гранаты), кроме decoy выше.
	if (ContainsFold(name, "weapon_"))
		return true;
	return false;
}

static uint16_t GetWeaponItemDefIndex(CEntityInstance* pWeapon)
{
	if (!pWeapon)
		return 0;
	// CEconEntity::m_AttributeManager.m_Item.m_iItemDefinitionIndex
	int32_t attrOff = Schema_GetOffset("CEconEntity", "m_AttributeManager");
	int32_t itemOff = Schema_GetOffset("CAttributeContainer", "m_Item");
	int32_t defOff = Schema_GetOffset("CEconItemView", "m_iItemDefinitionIndex");
	if (attrOff < 0 || itemOff < 0 || defOff < 0)
		return 0;
	auto* pDef = reinterpret_cast<uint16_t*>(
		reinterpret_cast<uint8_t*>(pWeapon) + attrOff + itemOff + defOff);
	return *pDef;
}

static bool IsDecoyWeaponEntity(CEntityInstance* pWeapon)
{
	if (!pWeapon)
		return false;
	if (IsDecoyDesignerName(GetDesignerName(pWeapon)))
		return true;
	// item def 47 = weapon_decoy (надёжнее classname на кадре Give).
	return GetWeaponItemDefIndex(pWeapon) == 47;
}

static CUtlVector<CEntityHandle>* GetMyWeapons(void* pWs)
{
	if (!pWs)
		return nullptr;
	int32_t weaponsOff = Schema_GetOffset("CPlayer_WeaponServices", "m_hMyWeapons");
	if (weaponsOff < 0)
		return nullptr;
	return reinterpret_cast<CUtlVector<CEntityHandle>*>(
		reinterpret_cast<uint8_t*>(pWs) + weaponsOff);
}

static CEntityInstance* FindDecoyWeapon(void* pWs)
{
	auto* pWeapons = GetMyWeapons(pWs);
	if (!pWeapons)
		return nullptr;

	const int weaponCount = pWeapons->Count();
	const int limit = weaponCount < kMaxWeaponsPerPlayer ? weaponCount : kMaxWeaponsPerPlayer;
	for (int i = 0; i < limit; i++)
	{
		CEntityInstance* pWeapon = HandleToEntity((*pWeapons)[i]);
		if (IsDecoyWeaponEntity(pWeapon))
			return pWeapon;
	}
	return nullptr;
}

/// Source2Mod/CS2Fixes: m_iAmmo на сервисе — через __m_pChainEntity + NetworkStateChanged.
struct WeaponServicesChainer
{
	CEntityInstance* m_pEntity;
	uint8_t pad[24];
	ChangeAccessorFieldPathIndex_t m_PathIndex;
};

static void WeaponServices_NetworkStateChanged(void* pWs, int32_t fieldOff)
{
	if (!pWs || fieldOff < 0)
		return;
	int32_t chainOff = Schema_GetOffset("CPlayer_WeaponServices", "__m_pChainEntity");
	if (chainOff < 0)
		chainOff = Schema_GetOffset("CPlayerPawnComponent", "__m_pChainEntity");
	if (chainOff < 0)
		return;
	auto* ch = reinterpret_cast<WeaponServicesChainer*>(
		reinterpret_cast<uint8_t*>(pWs) + chainOff);
	if (!ch->m_pEntity)
		return;
	ch->m_pEntity->NetworkStateChanged(
		NetworkStateChangedData(static_cast<uint32>(fieldOff), -1, ch->m_PathIndex));
}

static uint16_t GetDecoyAmmoStock(void* pWs)
{
	if (!pWs)
		return 0;
	int32_t ammoOff = Schema_GetOffset("CPlayer_WeaponServices", "m_iAmmo");
	if (ammoOff < 0)
		return 0;
	auto* pAmmo = reinterpret_cast<uint16_t*>(
		reinterpret_cast<uint8_t*>(pWs) + ammoOff);
	return pAmmo[kDecoyAmmoIndex];
}

/// Держим m_iAmmo[17] высоким — иначе после броска entity удаляется и остаётся нож.
static void SetDecoyAmmoStock(void* pWs, uint16_t count)
{
	if (!pWs)
		return;
	int32_t ammoOff = Schema_GetOffset("CPlayer_WeaponServices", "m_iAmmo");
	if (ammoOff < 0)
		return;
	auto* pAmmo = reinterpret_cast<uint16_t*>(
		reinterpret_cast<uint8_t*>(pWs) + ammoOff);
	if (pAmmo[kDecoyAmmoIndex] == count)
		return;
	pAmmo[kDecoyAmmoIndex] = count;
	WeaponServices_NetworkStateChanged(pWs, ammoOff);
}

static void DropWeaponVirtual(void* pWs, CEntityInstance* pWeapon)
{
	if (!pWs || !pWeapon)
		return;
	void** vtable = *reinterpret_cast<void***>(pWs);
	if (!vtable)
		return;
	auto fn = reinterpret_cast<DropWeaponVFn>(vtable[kDropWeaponVtableIndex]);
	if (!fn)
		return;
	fn(pWs, pWeapon, nullptr, nullptr);
}

static void SelectItemWeapon(void* pWs, CEntityInstance* pWeapon)
{
	if (!pWs || !pWeapon)
		return;
	void** vtable = *reinterpret_cast<void***>(pWs);
	if (!vtable)
		return;
	auto fn = reinterpret_cast<SelectItemFn>(vtable[kSelectItemVtableIndex]);
	if (!fn)
		return;
	fn(pWs, pWeapon, 0);
}

/// m_flNextAttack (CCSPlayer_WeaponServices) блокирует SelectItem сразу после броска.
static void ClearWeaponNextAttack(void* pWs)
{
	if (!pWs)
		return;
	CGlobalVars* gv = GetGlobals();
	if (!gv)
		return;
	int32_t off = Schema_GetOffset("CCSPlayer_WeaponServices", "m_flNextAttack");
	if (off < 0)
		return;
	// GameTime_t — один float в layout.
	*reinterpret_cast<float*>(reinterpret_cast<uint8_t*>(pWs) + off) = gv->curtime;
	WeaponServices_NetworkStateChanged(pWs, off);
}

static bool IsDecoyThrowBusy(CEntityInstance* pDecoy)
{
	if (!pDecoy)
		return false;
	if (Schema_Get<bool>(pDecoy, "CBaseCSGrenade", "m_bPinPulled", false))
		return true;
	if (Schema_Get<bool>(pDecoy, "CBaseCSGrenade", "m_bThrowAnimating", false))
		return true;
	return Schema_Get<float>(pDecoy, "CBaseCSGrenade", "m_fThrowTime", 0.f) > 0.f;
}

/// После броска entity остаётся с m_bRedraw=true: HUD «декой», рук нет, PrimaryAttack no-op.
static bool IsDecoyPostThrowStuck(CEntityInstance* pDecoy)
{
	if (!pDecoy || IsDecoyThrowBusy(pDecoy))
		return false;
	return Schema_Get<bool>(pDecoy, "CBaseCSGrenade", "m_bRedraw", false);
}

/// Только SelectItem + ammo. Holster/EquipWeapon/slot3 рвут бросок («в никуда»).
static void DeployDecoyInHand(void* pWs, CEntityInstance* pDecoy)
{
	if (!pWs || !pDecoy)
		return;
	ClearWeaponNextAttack(pWs);
	SetDecoyAmmoStock(pWs, kDecoyAmmoStock);
	SelectItemWeapon(pWs, pDecoy);
}

static void KillWeaponEntity(CEntityInstance* pPawn, void* pWs, CEntityInstance* pWeapon)
{
	if (!pWeapon)
		return;
	DropWeaponVirtual(pWs, pWeapon);
	if (pPawn && g_fnRemovePlayerItem)
		g_fnRemovePlayerItem(pPawn, pWeapon);
	Entity_AcceptInput(pWeapon, "Kill");
}

static CEntityInstance* GiveDecoyNative(CEntityInstance* pPawn, void* pWs)
{
	void* pItemServices = GetItemServices(pPawn);
	if (!pItemServices)
		return nullptr;

	CEntityInstance* pGiven = nullptr;

	void** vt = *reinterpret_cast<void***>(pItemServices);
	if (vt)
	{
		auto vfn = reinterpret_cast<GiveNamedItemVFn>(vt[kGiveNamedItemVtableIndex]);
		if (vfn)
			pGiven = vfn(pItemServices, "weapon_decoy");
	}

	if (!pGiven && g_fnGiveNamedItem)
	{
		pGiven = g_fnGiveNamedItem(
			pItemServices, "weapon_decoy", nullptr, nullptr, nullptr, nullptr);
	}

	if (pGiven)
		return pGiven;
	return FindDecoyWeapon(pWs);
}

static CEntityInstance* GiveFreshDecoy(CEntityInstance* pPawn, void* pWs)
{
	CEntityInstance* pOld = FindDecoyWeapon(pWs);
	if (pOld)
		KillWeaponEntity(pPawn, pWs, pOld);

	CEntityInstance* pDecoy = GiveDecoyNative(pPawn, pWs);
	if (!pDecoy)
		pDecoy = FindDecoyWeapon(pWs);
	return pDecoy;
}

static void SetDecoyFightHealth(CEntityInstance* pPawn)
{
	if (!pPawn)
		return;
	Schema_SetNetworked<int32_t>(pPawn, "CBaseEntity", "m_iHealth", 1);
	Schema_SetNetworked<int32_t>(pPawn, "CBaseEntity", "m_iMaxHealth", 1);
	Schema_SetNetworked<int32_t>(pPawn, "CCSPlayerPawn", "m_ArmorValue", 0);
}

/// WASD-меню пишет 0 каждый тик — принудительно 1 без early-out Schema_SetNetworked.
static void EnsureDecoyFightCanMove(CEntityInstance* pPawn)
{
	if (!pPawn)
		return;
	int32_t off = Schema_GetOffset("CCSPlayerPawn", "m_flVelocityModifier");
	if (off < 0)
		return;
	auto* pMod = reinterpret_cast<float*>(reinterpret_cast<uint8_t*>(pPawn) + off);
	if (*pMod >= 0.99f)
		return;
	*pMod = 1.0f;
	Schema_NetworkStateChanged(pPawn, off);
}

static bool IsKnifeDesignerName(const char* name)
{
	return ContainsFold(name, "knife")
		|| ContainsFold(name, "bayonet")
		|| ContainsFold(name, "fists");
}

/// stripKnives=false сразу после броска (нужен switch-back); =true когда decoy уже active.
static void StripNonDecoyWeapons(CEntityInstance* pPawn, void* pWs, CEntityInstance* pKeepDecoy, bool stripKnives)
{
	auto* pWeapons = GetMyWeapons(pWs);
	if (!pWeapons)
		return;

	CEntityHandle toKill[kMaxWeaponsPerPlayer];
	int n = 0;

	const int weaponCount = pWeapons->Count();
	const int limit = weaponCount < kMaxWeaponsPerPlayer ? weaponCount : kMaxWeaponsPerPlayer;
	for (int i = 0; i < limit; i++)
	{
		CEntityInstance* pWeapon = HandleToEntity((*pWeapons)[i]);
		if (!pWeapon || pWeapon == pKeepDecoy || IsDecoyWeaponEntity(pWeapon))
			continue;
		const char* name = GetDesignerName(pWeapon);
		if (!stripKnives)
		{
			if (IsKnifeDesignerName(name) || !name || !*name)
				continue;
		}
		toKill[n++] = (*pWeapons)[i];
	}

	for (int i = 0; i < n; i++)
	{
		CEntityInstance* pWeapon = HandleToEntity(toKill[i]);
		if (!pWeapon || pWeapon == pKeepDecoy || IsDecoyWeaponEntity(pWeapon))
			continue;

		DropWeaponVirtual(pWs, pWeapon);
		if (g_fnRemovePlayerItem)
			g_fnRemovePlayerItem(pPawn, pWeapon);
		Entity_AcceptInput(pWeapon, "Kill");
	}
}

static void ClientForceDecoySlot(int iSlot)
{
	if (!g_pEngine || iSlot < 0 || iSlot >= CR_MAXPLAYERS)
		return;
	// Только slot9. slot3 во время/после броска отменяет гранату («в никуда»).
	g_pEngine->ClientCommand(CPlayerSlot(iSlot), "slot9");
}

static void ApplyDecoyFightCvars()
{
	CConVarRef<int32> total("ammo_grenade_limit_total");
	CConVarRef<int32> deflt("ammo_grenade_limit_default");
	if (total.IsValidRef() && total.IsConVarDataAvailable())
		total.Set(32);
	else if (g_pEngine)
		g_pEngine->ServerCommand("ammo_grenade_limit_total 32\n");

	if (deflt.IsValidRef() && deflt.IsConVarDataAvailable())
		deflt.Set(32);
	else if (g_pEngine)
		g_pEngine->ServerCommand("ammo_grenade_limit_default 32\n");
}

/// 1) strip пушек (нож пока держим)
/// 2) Give decoy + ammo + SelectItem
/// 3) DropWeapon+Kill ножа
/// 4) SelectItem снова
static void ApplyDecoyFightToPlayer(int iSlot, bool forceGive)
{
	(void)forceGive;
	CEntityInstance* pPawn = GetPawnBySlot(iSlot);
	if (!pPawn || !IsPlayerAlive(iSlot))
		return;

	void* pWs = GetWeaponServices(pPawn);
	if (!pWs)
		return;

	SetDecoyFightHealth(pPawn);

	// Сначала убрать стволы/шприц, нож пока держим — иначе empty-hands после Give.
	{
		auto* pWeapons = GetMyWeapons(pWs);
		if (pWeapons)
		{
			CEntityHandle guns[kMaxWeaponsPerPlayer];
			int gunN = 0;
			const int weaponCount = pWeapons->Count();
			const int limit = weaponCount < kMaxWeaponsPerPlayer ? weaponCount : kMaxWeaponsPerPlayer;
			for (int i = 0; i < limit; i++)
			{
				CEntityInstance* pWeapon = HandleToEntity((*pWeapons)[i]);
				if (!pWeapon)
					continue;
				const char* name = GetDesignerName(pWeapon);
				if (!name || !*name)
					continue;
				if (IsDecoyDesignerName(name))
					continue;
				if (ContainsFold(name, "knife") || ContainsFold(name, "bayonet") || ContainsFold(name, "fists"))
					continue;
				if (!IsDecoyFightDisallowedWeapon(name))
					continue;
				guns[gunN++] = (*pWeapons)[i];
			}
			for (int i = 0; i < gunN; i++)
			{
				CEntityInstance* pWeapon = HandleToEntity(guns[i]);
				if (!pWeapon)
					continue;
				DropWeaponVirtual(pWs, pWeapon);
				if (g_fnRemovePlayerItem)
					g_fnRemovePlayerItem(pPawn, pWeapon);
				Entity_AcceptInput(pWeapon, "Kill");
			}
		}
	}

	CEntityInstance* pDecoy = FindDecoyWeapon(pWs);
	if (!pDecoy)
		pDecoy = GiveDecoyNative(pPawn, pWs);
	if (!pDecoy)
		pDecoy = FindDecoyWeapon(pWs);
	if (!pDecoy)
		return;

	DeployDecoyInHand(pWs, pDecoy);
	StripNonDecoyWeapons(pPawn, pWs, pDecoy, true);
	DeployDecoyInHand(pWs, pDecoy);
	ClientForceDecoySlot(iSlot);
	EnsureDecoyFightCanMove(pPawn);
}

static void ApplyDecoyFightToAll(bool forceGive)
{
	for (int i = 0; i < CR_MAXPLAYERS; i++)
	{
		if (GetPlayerTeamNum(i) <= 1)
			continue;
		ApplyDecoyFightToPlayer(i, forceGive);
	}
}

static void ScheduleDecoyRefill(int iSlot)
{
	if (iSlot < 0 || iSlot >= CR_MAXPLAYERS)
		return;
	CGlobalVars* gv = GetGlobals();
	if (!gv)
		return;
	g_flDecoyRefillAt[iSlot] = gv->curtime + kDecoyRefillDelay;
}

static void TickDecoyFight(CGlobalVars* gv)
{
	ResolveWeaponFns();

	for (int i = 0; i < CR_MAXPLAYERS; i++)
	{
		if (GetPlayerTeamNum(i) <= 1)
			continue;

		if (g_flDecoyRefillAt[i] > 0.f && gv->curtime >= g_flDecoyRefillAt[i])
		{
			g_flDecoyRefillAt[i] = 0.f;
			CEntityInstance* pPawn = GetPawnBySlot(i);
			void* pWs = pPawn ? GetWeaponServices(pPawn) : nullptr;
			if (!pPawn || !pWs || !IsPlayerAlive(i))
				continue;

			// Свежий Give если entity в m_bRedraw; иначе SelectItem + slot4.
			CEntityInstance* pDecoy = FindDecoyWeapon(pWs);
			if (!pDecoy || IsDecoyPostThrowStuck(pDecoy))
				pDecoy = GiveFreshDecoy(pPawn, pWs);
			if (!pDecoy)
				continue;

			DeployDecoyInHand(pWs, pDecoy);
			StripNonDecoyWeapons(pPawn, pWs, pDecoy, false);
			DeployDecoyInHand(pWs, pDecoy);
			ClientForceDecoySlot(i);
			EnsureDecoyFightCanMove(pPawn);
		}
	}

	if (gv->curtime < g_flNextDecoyFightTick)
		return;
	g_flNextDecoyFightTick = gv->curtime + kDecoyFightInterval;

	ApplyDecoyFightCvars();

	for (int i = 0; i < CR_MAXPLAYERS; i++)
	{
		if (GetPlayerTeamNum(i) <= 1)
			continue;

		CEntityInstance* pPawn = GetPawnBySlot(i);
		void* pWs = pPawn ? GetWeaponServices(pPawn) : nullptr;
		if (!pPawn || !pWs || !IsPlayerAlive(i))
			continue;

		SetDecoyFightHealth(pPawn);
		EnsureDecoyFightCanMove(pPawn);

		CEntityInstance* pDecoy = FindDecoyWeapon(pWs);
		if (!pDecoy)
		{
			ApplyDecoyFightToPlayer(i, false);
			continue;
		}

		SetDecoyAmmoStock(pWs, kDecoyAmmoStock);

		// Pin/throw — только ammo+move, иначе бросок «в никуда».
		if (IsDecoyThrowBusy(pDecoy))
			continue;

		CEntityHandle hActive = Schema_Get<CEntityHandle>(pWs, "CPlayer_WeaponServices", "m_hActiveWeapon");
		CEntityInstance* pActive = HandleToEntity(hActive);

		if (IsDecoyPostThrowStuck(pDecoy) || GetDecoyAmmoStock(pWs) < kDecoyAmmoLowWater)
		{
			pDecoy = GiveFreshDecoy(pPawn, pWs);
			if (!pDecoy)
			{
				ApplyDecoyFightToPlayer(i, false);
				continue;
			}
			DeployDecoyInHand(pWs, pDecoy);
			StripNonDecoyWeapons(pPawn, pWs, pDecoy, false);
			DeployDecoyInHand(pWs, pDecoy);
			ClientForceDecoySlot(i);
			continue;
		}

		if (!IsDecoyWeaponEntity(pActive))
		{
			DeployDecoyInHand(pWs, pDecoy);
			ClientForceDecoySlot(i);
			StripNonDecoyWeapons(pPawn, pWs, pDecoy, false);
			continue;
		}

		// Decoy в руках — нож можно снять.
		StripNonDecoyWeapons(pPawn, pWs, pDecoy, true);
	}
}

static void TickRoundMode()
{
	if (g_RoundMode == CRRoundMode::None)
		return;

	CGlobalVars* gv = GetGlobals();
	if (!gv)
		return;

	if (g_RoundMode == CRRoundMode::DecoyFight)
	{
		TickDecoyFight(gv);
		return;
	}

	if (g_RoundMode != CRRoundMode::OneBullet)
		return;

	if (gv->curtime < g_flNextOneBulletTick)
		return;
	g_flNextOneBulletTick = gv->curtime + kOneBulletInterval;

	for (int i = 0; i < CR_MAXPLAYERS; i++)
	{
		if (GetPlayerTeamNum(i) <= 1)
			continue;
		ApplyOneBulletToPlayer(i, false);
	}
}

void Rounds_OnGameFrame()
{
	TickRoundMode();
}

static CEntityInstance* GetActiveWeapon(CEntityInstance* pPawn)
{
	void* pWs = GetWeaponServices(pPawn);
	if (!pWs)
		return nullptr;

	CEntityHandle hActive = Schema_Get<CEntityHandle>(pWs, "CPlayer_WeaponServices", "m_hActiveWeapon");
	return HandleToEntity(hActive);
}

static CRGrenadeType PickRandomGrenadeType()
{
	// Fair bag over types that have a resolved native Create factory.
	if (g_nGrenadeBagLeft <= 0)
	{
		static constexpr CRGrenadeType kAll[] = {
			CRGrenadeType::HE, CRGrenadeType::Molotov, CRGrenadeType::Decoy, CRGrenadeType::Flash
		};
		int n = 0;
		for (CRGrenadeType t : kAll)
		{
			if (EntityUtils_HasFactoryForType(t))
				g_nGrenadeBag[n++] = static_cast<int>(t);
		}
		if (n <= 0)
			return CRGrenadeType::HE;

		for (int i = n - 1; i > 0; --i)
		{
			const int j = static_cast<unsigned>(std::rand()) % (i + 1);
			const int tmp = g_nGrenadeBag[i];
			g_nGrenadeBag[i] = g_nGrenadeBag[j];
			g_nGrenadeBag[j] = tmp;
		}
		g_nGrenadeBagLeft = n;
	}

	return static_cast<CRGrenadeType>(g_nGrenadeBag[--g_nGrenadeBagLeft]);
}

static bool IsEmptyDryFire(int iSlot, CEntityInstance* pWeapon)
{
	if (iSlot < 0 || iSlot >= CR_MAXPLAYERS || !pWeapon)
		return false;

	const int32_t clip = Schema_Get<int32_t>(pWeapon, "CBasePlayerWeapon", "m_iClip1", -1);
	// Unknown clip (schema miss) — never suppress grenade spawn.
	if (clip < 0)
		return false;

	const uint32_t weaponIndex = pWeapon->GetRefEHandle().GetEntryIndex();
	const int32_t prevClip = g_nLastClip[iSlot];
	const uint32_t prevWeapon = g_nLastWeaponIndex[iSlot];

	g_nLastClip[iSlot] = clip;
	g_nLastWeaponIndex[iSlot] = weaponIndex;

	// True empty click: clip stayed at 0. Do NOT require clip decrease —
	// VIP / refill plugins often restore m_iClip1 before weapon_fire runs.
	if (prevWeapon == weaponIndex && prevClip == 0 && clip == 0)
		return true;

	return false;
}

static void RememberClipAfterReload(int iSlot, CEntityInstance* pWeapon)
{
	if (iSlot < 0 || iSlot >= CR_MAXPLAYERS || !pWeapon)
		return;
	const int32_t clip = Schema_Get<int32_t>(pWeapon, "CBasePlayerWeapon", "m_iClip1", -1);
	if (clip < 0)
		return;
	g_nLastClip[iSlot] = clip;
	g_nLastWeaponIndex[iSlot] = pWeapon->GetRefEHandle().GetEntryIndex();
}

static void SpawnGrenadeShotForPlayer(int iSlot, const char* weaponName)
{
	CEntityInstance* pPawn = GetPawnBySlot(iSlot);
	if (!pPawn || !IsPlayerAlive(iSlot))
		return;

	CEntityInstance* pWeapon = GetActiveWeapon(pPawn);
	const char* activeName = GetDesignerName(pWeapon);
	if (!pWeapon || IsExcludedWeapon(activeName))
		return;

	// Event weapon name (without "weapon_" prefix sometimes) — reject mismatches / empty.
	if (weaponName && *weaponName)
	{
		if (!strcmp(weaponName, "knife") || !strncmp(weaponName, "knife_", 6))
			return;
		if (strstr(weaponName, "hegrenade") || strstr(weaponName, "flashbang")
			|| strstr(weaponName, "smokegrenade") || strstr(weaponName, "molotov")
			|| strstr(weaponName, "incgrenade") || strstr(weaponName, "decoy")
			|| strstr(weaponName, "taser") || strstr(weaponName, "c4"))
			return;
	}

	if (IsEmptyDryFire(iSlot, pWeapon))
		return;

	CGlobalVars* gv = GetGlobals();
	if (!gv)
		return;

	if (iSlot < 0 || iSlot >= CR_MAXPLAYERS)
		return;
	// Debounce duplicate events only — must stay below fastest weapon cycle (~0.08–0.1s).
	if (gv->curtime < g_flNextGrenadeShot[iSlot])
		return;
	g_flNextGrenadeShot[iSlot] = gv->curtime + kGrenadeShotDebounce;

	if (!EntityUtils_HasGrenadeFactories())
	{
		EntityUtils_RetryGrenadeFactories();
		if (!EntityUtils_HasGrenadeFactories())
		{
			CR_Log("GrenadeShot: entity spawn helpers not ready");
			return;
		}
	}

	CRVec3 origin{};
	CRVec3 viewOff{};
	CRQAngle eye{};
	if (!Entity_GetAbsOrigin(pPawn, origin))
		return;
	Entity_GetViewOffset(pPawn, viewOff);
	if (!Entity_GetEyeAngles(pPawn, eye))
		return;

	CRVec3 eyePos = CR_VecAdd(origin, viewOff);
	CRVec3 forward{};
	CR_AngleVectors(eye, forward);
	eyePos = CR_VecAdd(eyePos, CR_VecScale(forward, 16.f));
	CRVec3 velocity = CR_VecScale(forward, kGrenadeThrowSpeed);

	const int team = Schema_Get<uint8_t>(pPawn, "CBaseEntity", "m_iTeamNum");
	const CRGrenadeType type = PickRandomGrenadeType();

	CEntityInstance* pNade = Entity_CreateGrenadeProjectile(type, eyePos, eye, velocity, pPawn, team);
	if (!pNade)
		CR_Log("GrenadeShot: spawn failed (type=%d)", static_cast<int>(type));
	else
		CR_Log("GrenadeShot: spawned type=%d for slot %d", static_cast<int>(type), iSlot);
}

void Rounds_OnWeaponFire(int iSlot)
{
	Rounds_OnWeaponFireEvent(iSlot, nullptr);
}

void Rounds_OnWeaponFireEvent(int iSlot, const char* weaponName)
{
	if (g_RoundMode == CRRoundMode::GrenadeShot)
	{
		// Native ::Create fills weapon VData — C# CreateEntityByName does not detonate.
		SpawnGrenadeShotForPlayer(iSlot, weaponName);
		return;
	}

	if (g_RoundMode == CRRoundMode::DecoyFight)
	{
		// CS2 weapon_fire: "decoy" / "weapon_decoy"; пустая строка тоже считаем броском.
		const bool isDecoy = !weaponName || !*weaponName
			|| strstr(weaponName, "decoy") != nullptr;
		if (isDecoy)
		{
			// Сразу доливаем ammo — не ждём конец анимации, иначе при спаме запас уходит в 0.
			CEntityInstance* pPawn = GetPawnBySlot(iSlot);
			void* pWs = pPawn ? GetWeaponServices(pPawn) : nullptr;
			if (pWs)
				SetDecoyAmmoStock(pWs, kDecoyAmmoStock);
			ScheduleDecoyRefill(iSlot);
		}
		return;
	}

	if (g_RoundMode != CRRoundMode::OneBullet)
		return;

	ApplyOneBulletToPlayer(iSlot, false);
}

void Rounds_OnWeaponReload(int iSlot)
{
	if (g_RoundMode == CRRoundMode::GrenadeShot)
	{
		CEntityInstance* pPawn = GetPawnBySlot(iSlot);
		if (pPawn)
			RememberClipAfterReload(iSlot, GetActiveWeapon(pPawn));
		return;
	}

	if (g_RoundMode != CRRoundMode::OneBullet)
		return;

	ApplyOneBulletToPlayer(iSlot, true);
}
