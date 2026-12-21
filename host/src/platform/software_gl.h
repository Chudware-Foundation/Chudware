// Windows only: draw with Mesa's software OpenGL where the graphics driver has no OpenGL 3.3.
//
// Virtual machines, remote sessions and computers without a vendor driver offer only Windows'
// own OpenGL 1.1, so the window cannot be made there. Setup installs Mesa (llvmpipe) among the
// helper programs, in <appdata>/Chudware/tools/mesa. The app then starts itself again with
// Mesa's opengl32.dll loaded before GLFW asks for one, so GLFW's opengl32.dll is Mesa's.
// Nothing is registered for the rest of the computer.
#pragma once

#ifdef _WIN32
namespace chudware::platform {

// First thing in main(): when this start was asked to use Mesa, wait for the start that asked
// to exit (it holds the one-window lock) and load Mesa's opengl32.dll.
void prepareSoftwareGl();

// The window had no OpenGL 3.3. Start this program again with Mesa, setting Mesa up first if
// the helper programs are not set up yet, and return true; the caller then exits. False when
// this start already used Mesa or Mesa could not be set up.
bool restartWithSoftwareGl();

}  // namespace chudware::platform
#endif
