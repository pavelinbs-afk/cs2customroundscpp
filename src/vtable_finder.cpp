#include "vtable_finder.h"

#include <cstring>
#include <cstdio>
#include <string>

#include <tier0/dbg.h>

#ifdef __linux__

#include <dlfcn.h>
#include <elf.h>
#include <fcntl.h>
#include <link.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <vector>

struct SectionRange
{
	std::string name;
	uint8_t* base = nullptr;
	size_t size = 0;
};

struct ModuleSections
{
	uintptr_t loadBase = 0;
	std::vector<SectionRange> sections;
	const SectionRange* Get(const char* name) const
	{
		for (auto& s : sections)
			if (s.name == name)
				return &s;
		return nullptr;
	}
};

static bool ReadSections(const char* moduleSuffix, ModuleSections& out)
{
	struct CbData { const char* suffix; std::string path; uintptr_t base = 0; bool found = false; };
	CbData cb{moduleSuffix};

	dl_iterate_phdr([](struct dl_phdr_info* info, size_t, void* dataPtr) -> int {
		CbData* d = reinterpret_cast<CbData*>(dataPtr);
		size_t nameLen = strlen(info->dlpi_name);
		size_t sufLen = strlen(d->suffix);
		if (nameLen >= sufLen && !strcmp(info->dlpi_name + nameLen - sufLen, d->suffix))
		{
			// Metamod's loader shim is also called libserver.so and lives
			// under addons/ — we want the real game binary.
			if (strstr(info->dlpi_name, "/addons/"))
				return 0;
			d->path = info->dlpi_name;
			d->base = info->dlpi_addr;
			d->found = true;
			return 1;
		}
		return 0;
	}, &cb);

	if (!cb.found)
	{
		Warning("[CR] vtable: module %s is not loaded\n", moduleSuffix);
		return false;
	}

	int fd = open(cb.path.c_str(), O_RDONLY);
	if (fd == -1)
		return false;

	struct stat st;
	if (fstat(fd, &st) != 0)
	{
		close(fd);
		return false;
	}

	void* map = mmap(nullptr, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
	close(fd);
	if (map == MAP_FAILED)
		return false;

	auto* ehdr = static_cast<ElfW(Ehdr)*>(map);
	auto* shdrs = reinterpret_cast<ElfW(Shdr)*>(reinterpret_cast<uintptr_t>(ehdr) + ehdr->e_shoff);
	const char* strTab = reinterpret_cast<const char*>(reinterpret_cast<uintptr_t>(ehdr) + shdrs[ehdr->e_shstrndx].sh_offset);

	out.loadBase = cb.base;
	for (int i = 0; i < ehdr->e_shnum; i++)
	{
		ElfW(Shdr)* shdr = &shdrs[i];
		const char* name = strTab + shdr->sh_name;
		if (!*name || !(shdr->sh_flags & SHF_ALLOC))
			continue;
		SectionRange s;
		s.name = name;
		s.base = reinterpret_cast<uint8_t*>(cb.base + shdr->sh_addr);
		s.size = shdr->sh_size;
		out.sections.push_back(std::move(s));
	}

	munmap(map, st.st_size);
	return true;
}

static void* SearchBytes(const uint8_t* haystack, size_t haySize, const void* needle, size_t needleSize)
{
	if (!haystack || haySize < needleSize || !needleSize)
		return nullptr;
	const uint8_t* n = static_cast<const uint8_t*>(needle);
	for (size_t i = 0; i + needleSize <= haySize; i++)
	{
		if (haystack[i] == n[0] && !memcmp(haystack + i, n, needleSize))
			return const_cast<uint8_t*>(haystack + i);
	}
	return nullptr;
}

static void* FindBytes(const SectionRange* sec, const void* pattern, size_t len)
{
	if (!sec)
		return nullptr;
	return SearchBytes(sec->base, sec->size, pattern, len);
}

// Finds occurrences of an 8-byte pointer value in a section.
static void* FindPointer(const SectionRange* sec, void* value, void* startAfter = nullptr)
{
	if (!sec)
		return nullptr;
	uint8_t* from = sec->base;
	size_t size = sec->size;
	if (startAfter)
	{
		uint8_t* s = static_cast<uint8_t*>(startAfter) + sizeof(void*);
		if (s < sec->base || s >= sec->base + sec->size)
			return nullptr;
		size -= (s - sec->base);
		from = s;
	}
	return SearchBytes(from, size, &value, sizeof(void*));
}

void* FindVirtualTable(const char* moduleSuffix, const char* className)
{
	ModuleSections mod;
	if (!ReadSections(moduleSuffix, mod))
		return nullptr;

	// 1. Mangled type name string in .rodata: "<len><name>\0"
	char mangled[256];
	snprintf(mangled, sizeof(mangled), "%zu%s", strlen(className), className);

	void* typeNameStr = FindBytes(mod.Get(".rodata"), mangled, strlen(mangled) + 1);
	if (!typeNameStr)
	{
		Warning("[CR] vtable: type descriptor for %s not found\n", className);
		return nullptr;
	}

	// 2. type_info object references the name string (second field of typeinfo)
	void* typeNameSlot = FindPointer(mod.Get(".data.rel.ro"), typeNameStr);
	if (!typeNameSlot)
	{
		Warning("[CR] vtable: type_info for %s not found\n", className);
		return nullptr;
	}
	void* typeInfo = static_cast<uint8_t*>(typeNameSlot) - sizeof(void*);

	// 3. vtable layout: [offset-to-top][typeinfo*][vfunc0]...
	//    take the match whose offset-to-top is 0 (the primary vtable)
	for (const char* secName : {".data.rel.ro", ".data.rel.ro.local"})
	{
		const SectionRange* sec = mod.Get(secName);
		void* hit = nullptr;
		while ((hit = FindPointer(sec, typeInfo, hit)) != nullptr)
		{
			int64_t offsetToTop = *reinterpret_cast<int64_t*>(static_cast<uint8_t*>(hit) - sizeof(void*));
			if (offsetToTop == 0)
				return static_cast<uint8_t*>(hit) + sizeof(void*);
		}
	}

	Warning("[CR] vtable: vtable for %s not found\n", className);
	return nullptr;
}

static bool ParseHexNibble(char c, uint8_t& out)
{
	if (c >= '0' && c <= '9') { out = (uint8_t)(c - '0'); return true; }
	if (c >= 'A' && c <= 'F') { out = (uint8_t)(c - 'A' + 10); return true; }
	if (c >= 'a' && c <= 'f') { out = (uint8_t)(c - 'a' + 10); return true; }
	return false;
}

void* FindFunctionSignature(const char* moduleSuffix, const char* sectionName, const char* idaSig)
{
	if (!moduleSuffix || !idaSig || !*idaSig)
		return nullptr;

	std::vector<uint8_t> pattern;
	std::vector<uint8_t> mask; // 1 = must match, 0 = wildcard

	const char* p = idaSig;
	while (*p)
	{
		while (*p == ' ')
			p++;
		if (!*p)
			break;

		// IDA: '?' and '??' both mean one wildcard byte.
		if (*p == '?')
		{
			pattern.push_back(0);
			mask.push_back(0);
			p++;
			if (*p == '?')
				p++;
			continue;
		}

		if (!p[1])
			break;

		uint8_t hi = 0, lo = 0;
		if (!ParseHexNibble(p[0], hi) || !ParseHexNibble(p[1], lo))
			return nullptr;

		pattern.push_back((uint8_t)((hi << 4) | lo));
		mask.push_back(1);
		p += 2;
	}

	if (pattern.empty())
		return nullptr;

	ModuleSections mod;
	if (!ReadSections(moduleSuffix, mod))
		return nullptr;

	auto trySection = [&](const SectionRange* sec) -> void* {
		if (!sec || !sec->base || sec->size < pattern.size())
			return nullptr;
		for (size_t i = 0; i + pattern.size() <= sec->size; i++)
		{
			bool ok = true;
			for (size_t j = 0; j < pattern.size(); j++)
			{
				if (mask[j] && sec->base[i + j] != pattern[j])
				{
					ok = false;
					break;
				}
			}
			if (ok)
				return sec->base + i;
		}
		return nullptr;
	};

	// Prefer named section first (usually ".text").
	if (sectionName && *sectionName)
	{
		if (void* hit = trySection(mod.Get(sectionName)))
			return hit;
	}

	// Fallback: any allocated section that looks like code (.text*).
	for (const auto& sec : mod.sections)
	{
		if (sectionName && sec.name == sectionName)
			continue;
		if (sec.name.find(".text") == std::string::npos)
			continue;
		if (void* hit = trySection(&sec))
			return hit;
	}

	return nullptr;
}

void* FindFunctionSignatureAny(const char* moduleSuffix, const char* sectionName, const char* const* idaSigs)
{
	if (!idaSigs)
		return nullptr;
	for (int i = 0; idaSigs[i]; ++i)
	{
		if (void* hit = FindFunctionSignature(moduleSuffix, sectionName, idaSigs[i]))
			return hit;
	}
	return nullptr;
}

static bool LooksLikePrologue(const uint8_t* p)
{
	// endbr64; push rbp ...
	if (p[0] == 0xF3 && p[1] == 0x0F && p[2] == 0x1E && p[3] == 0xFA && p[4] == 0x55)
		return true;
	// push rbp
	if (p[0] == 0x55)
		return true;
	// absolute jmp [rip+0] — already hooked by CSS / another trampoline
	if (p[0] == 0xFF && p[1] == 0x25)
		return true;
	// near jmp
	if (p[0] == 0xE9)
		return true;
	return false;
}

static void* WalkBackToPrologue(uint8_t* from, const uint8_t* secBase, size_t maxBack = 512)
{
	for (size_t back = 0; back < maxBack; ++back)
	{
		uint8_t* cand = from - back;
		if (cand < secBase)
			break;
		if (!LooksLikePrologue(cand))
			continue;
		// Prefer real push-rbp / endbr prologues over mid-function coincidences:
		// require either endbr+push or push immediately followed by a common frame setup.
		if (cand[0] == 0xF3)
			return cand;
		if (cand[0] == 0x55)
		{
			// 55 66 0F EF C0 / 55 48 89 E5 / 55 48 8D ...
			if ((cand[1] == 0x66 && cand[2] == 0x0F) || cand[1] == 0x48 || cand[1] == 0x41)
				return cand;
		}
		if ((cand[0] == 0xFF && cand[1] == 0x25) || cand[0] == 0xE9)
			return cand; // already trampolined entry
	}
	return nullptr;
}

void* FindFunctionByStringRef(const char* moduleSuffix, const char* needle)
{
	if (!moduleSuffix || !needle || !*needle)
		return nullptr;

	ModuleSections mod;
	if (!ReadSections(moduleSuffix, mod))
		return nullptr;

	// Substring match (assert text continues after the function name, so no trailing NUL).
	const size_t nlen = strlen(needle);
	void* strHit = nullptr;
	for (const auto& sec : mod.sections)
	{
		if (sec.name.find(".rodata") == std::string::npos && sec.name != ".data")
			continue;
		strHit = SearchBytes(sec.base, sec.size, needle, nlen);
		if (strHit)
			break;
	}
	if (!strHit)
	{
		// Broad fallback across all allocated sections.
		for (const auto& sec : mod.sections)
		{
			strHit = SearchBytes(sec.base, sec.size, needle, nlen);
			if (strHit)
				break;
		}
	}
	if (!strHit)
		return nullptr;

	const uintptr_t strAddr = reinterpret_cast<uintptr_t>(strHit);

	for (const auto& sec : mod.sections)
	{
		if (sec.name.find(".text") == std::string::npos || !sec.base || sec.size < 7)
			continue;

		for (size_t i = 0; i + 7 <= sec.size; ++i)
		{
			const uint8_t* p = sec.base + i;
			// LEA r64, [rip+disp32]: REX.W (48/4C) 8D ModRM(mod=00,rm=101) disp32
			if (!((p[0] == 0x48 || p[0] == 0x4C) && p[1] == 0x8D && (p[2] & 0xC7) == 0x05))
				continue;
			const int32_t disp = *reinterpret_cast<const int32_t*>(p + 3);
			const uintptr_t target = reinterpret_cast<uintptr_t>(p + 7) + disp;
			if (target != strAddr)
				continue;

			if (void* pro = WalkBackToPrologue(sec.base + i, sec.base))
				return pro;
		}
	}

	return nullptr;
}

#else // !__linux__

void* FindVirtualTable(const char*, const char* className)
{
	Warning("[CR] vtable lookup is only implemented for Linux (%s)\n", className);
	return nullptr;
}

void* FindFunctionSignature(const char*, const char*, const char*)
{
	return nullptr;
}

void* FindFunctionSignatureAny(const char*, const char*, const char* const*)
{
	return nullptr;
}

void* FindFunctionByStringRef(const char*, const char*)
{
	return nullptr;
}

#endif
