#pragma once

#include <cstddef>

void* FindVirtualTable(const char* moduleSuffix, const char* className);
void* FindFunctionSignature(const char* moduleSuffix, const char* sectionName, const char* idaSig);
/// Tries signatures in order; stops at first hit. idaSigs is nullptr-terminated.
void* FindFunctionSignatureAny(const char* moduleSuffix, const char* sectionName, const char* const* idaSigs);
/// Locate a function via a unique string it references (RIP-relative LEA/MOV). Walks back to a prologue.
void* FindFunctionByStringRef(const char* moduleSuffix, const char* needle);
