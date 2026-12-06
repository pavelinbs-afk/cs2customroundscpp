#pragma once

bool GrenadeShotHook_Install();
void GrenadeShotHook_Uninstall();
bool GrenadeShotHook_IsInstalled();
/// True when TakeDamageOld entry is already trampolined (typically by CSS).
bool GrenadeShotHook_IsDelegated();
