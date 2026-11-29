#pragma once
// The SDL3 host window's ImGui layer (host_ui.cpp, n3 S5b): registers its hooks with the runtime
// (ps2_host_ui.h hostUiSetHooks). Called once before PS2Runtime::initialize.
void toaHostUiInstall();
