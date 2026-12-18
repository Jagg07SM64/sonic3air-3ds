/*
*	Part of the Oxygen Engine / Sonic 3 A.I.R. software distribution.
*	Copyright (C) 2017-2026 by Eukaryot
*
*	Published under the GNU GPLv3 open source software license, see license.txt
*	or https://www.gnu.org/licenses/gpl-3.0.en.html
*/

#include "sonic3air/pch.h"
#include "sonic3air/EngineDelegate.h"
#include "sonic3air/GameArgumentsReader.h"
#include "sonic3air/helper/PackageBuilder.h"
#include "sonic3air/platform/PlatformSpecifics.h"

#include "oxygen/platform/CommandForwarder.h"
#include "oxygen/platform/PlatformFunctions.h"

#ifdef RMX_USE_SDL3
	#include <SDL3/SDL_main.h>
#endif


// [Added for Switch platform] HJW: I know it's sloppy to put this here... it'll get moved afterwards
// Building with my env (msys2,gcc) requires this stub for some reason
#ifndef pathconf
long pathconf(const char* path, int name)
{
	errno = ENOSYS;
	return -1;
}
#endif

#if defined(PLATFORM_WINDOWS) & !defined(__GNUC__)
extern "C"
{
	// Tell graphics drivers to prefer the dedicated GPU, if there's integrated graphics as well
	_declspec(dllexport) uint32 NvOptimusEnablement = 1;
	_declspec(dllexport) int AmdPowerXpressRequestHighPerformance = 1;
}
#endif

#if defined(PLATFORM_3DS)
extern "C"
{
	// libctru: Size of the main thread's stack (the default is only 32 KB, which is way too small for the engine and the script runtime)
	uint32_t __stacksize__ = 1 * 1024 * 1024;
}
#endif

#if defined(PLATFORM_VITA)
extern "C"
{
	// Any value higher than 324 MB will make the game either boot without sound or just crash the PSVITA due to lack of physical RAM
	int _newlib_heap_size_user = 324 * 1024 * 1024;
	unsigned int sceUserMainThreadStackSize = 4 * 1024 * 1024;
}
#endif


#if defined(PLATFORM_3DS)

#include <3ds.h>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <malloc.h>

// The real "main" of the game, see below
static int gameMain(int argc, char** argv);

// Diagnostics for the .cia build: a tiny log written to the SD card, so that a crash at startup leaves a trace
//  -> Appends one line per call to "sdmc:/3ds/sonic3air/boot.log", and closes the file right away
static void bootLog(const char* text)
{
	FILE* f = fopen("sdmc:/3ds/sonic3air/boot.log", "a");
	if (nullptr == f)
		return;
	struct mallinfo mi = mallinfo();
	fprintf(f, "%s | app region total: %lu KB, malloc in use: %lu KB, malloc arena: %lu KB, linear free: %lu KB\n", text,
		(unsigned long)(osGetMemRegionSize(MEMREGION_APPLICATION) / 1024), (unsigned long)(mi.uordblks / 1024), (unsigned long)(mi.arena / 1024),
		(unsigned long)(linearSpaceFree() / 1024));
	fclose(f);
}

// Measures how much memory is really available: grabs 1 MB blocks from the normal heap and from the linear heap until it fails, then frees them again
static void bootLogMemoryProbe()
{
	static void* blocks[512];
	int heapBlocks = 0;
	while (heapBlocks < 512 && (blocks[heapBlocks] = malloc(1024 * 1024)) != nullptr)
		++heapBlocks;
	for (int i = 0; i < heapBlocks; ++i)
		free(blocks[i]);

	int linearBlocks = 0;
	while (linearBlocks < 512 && (blocks[linearBlocks] = linearAlloc(1024 * 1024)) != nullptr)
		++linearBlocks;
	for (int i = 0; i < linearBlocks; ++i)
		linearFree(blocks[i]);

	char text[128];
	snprintf(text, sizeof(text), "memory probe: normal heap can give %d MB, linear heap can give %d MB", heapBlocks, linearBlocks);
	bootLog(text);
}

static void bootTerminateHandler()
{
	bootLog("std::terminate called (uncaught C++ exception or abort)");
	abort();
}

namespace
{
	struct GameMainArgs
	{
		int mArgc = 0;
		char** mArgv = nullptr;
		int mResult = 0;
	};

	void gameMainThreadEntry(void* arg)
	{
		GameMainArgs& args = *static_cast<GameMainArgs*>(arg);
		args.mResult = gameMain(args.mArgc, args.mArgv);
	}
}

int main(int argc, char** argv)
{
	bootLog("main() reached");
	bootLogMemoryProbe();
	std::set_terminate(&bootTerminateHandler);

	// Run the whole game on a thread with a big stack of our own choosing
	//  -> The main thread's stack is small, and the script compiler recurses quite deeply; this does not depend on libctru's "__stacksize__" handling
	GameMainArgs args;
	args.mArgc = argc;
	args.mArgv = argv;

	s32 priority = 0x30;
	svcGetThreadPriority(&priority, CUR_THREAD_HANDLE);

	Thread thread = threadCreate(&gameMainThreadEntry, &args, 8 * 1024 * 1024, priority, -2, false);
	bootLog(nullptr != thread ? "game thread created" : "game thread FAILED to be created");
	if (nullptr == thread)
	{
		// Could not create the thread, just run on the main thread then
		return gameMain(argc, argv);
	}

	threadJoin(thread, U64_MAX);
	threadFree(thread);
	bootLog("game thread finished normally");
	return args.mResult;
}

static int gameMain(int argc, char** argv)
#else
int main(int argc, char** argv)
#endif
{
#if defined(PLATFORM_3DS)
	bootLog("gameMain() entered");
#endif
	EngineMain::earlySetup();
#if defined(PLATFORM_3DS)
	bootLog("earlySetup done");
#endif
	PlatformSpecifics::platformStartup();
#if defined(PLATFORM_3DS)
	bootLog("platformStartup done");
#endif
	CommandForwarder::setApplicationName("S3AIR");

	GameArgumentsReader arguments;

#if defined(PLATFORM_VITA) || defined(PLATFORM_3DS)
	argc = 0;
#else
	// Read command line arguments
	arguments.read(argc, argv);

	// For certain arguments, just try to forward them to an already running instance of S3AIR
	if (!arguments.mForwardedCommand.empty())
	{
		if (CommandForwarder::trySendCommand("ForwardedCommand:" + arguments.mForwardedCommand))
			return 0;
	}
	if (!arguments.mUrl.empty())
	{
		if (CommandForwarder::trySendCommand("ForwardedCommand:Url:" + arguments.mUrl))
			return 0;
	}
	if (arguments.mStop)
		return 0;

	// Make sure we're in the correct working directory
	PlatformFunctions::changeWorkingDirectory(arguments.mExecutableCallPath);
#endif

#if defined(PLATFORM_WINDOWS)
	// Check if the user has an old version of "audioremaster.bin", and remove it if that's the case
	//  -> As the newer installations don't include that file, it is most likely an out-dated one, and could cause problems (at least an assert) down the line
	if (FTX::FileSystem->exists(L"data/audioremaster.bin"))
		FTX::FileSystem->removeFile(L"data/audioremaster.bin");
#endif

#if !defined(PLATFORM_ANDROID) && !defined(PLATFORM_VITA) && !defined(PLATFORM_3DS)
	if (arguments.mPack)
	{
		PackageBuilder::performPacking();
		if (!arguments.mNativize && !arguments.mDumpCppDefinitions)		// In case multiple arguments got combined, the others would get ignored without this check
			return 0;
	}
#endif

	// Randomization is quite important for server communication
	randomize();

	try
	{
		// Create engine delegate and engine main instance
		EngineDelegate myDelegate;
		EngineMain myMain(myDelegate, arguments);

		// Evaluate some more arguments
		Configuration& config = Configuration::instance();
		if (arguments.mNativize)
		{
			config.mRunScriptNativization = 1;
			config.mScriptNativizationOutput = L"source/sonic3air/_nativized/NativizedCode.inc";
			config.mExitAfterScriptLoading = true;
		}
		if (arguments.mDumpCppDefinitions)
		{
			config.mDumpCppDefinitionsOutput = L"scripts/_reference/cpp_core_functions.lemon";
			config.mExitAfterScriptLoading = true;
		}

		// Now run the game
#if defined(PLATFORM_3DS)
		bootLog("engine created, starting execute()");
#endif
		myMain.execute();
#if defined(PLATFORM_3DS)
		bootLog("execute() returned");
#endif
	}
	catch (const std::exception& e)
	{
#if defined(PLATFORM_3DS)
		bootLog(e.what());
#endif
		RMX_ERROR("Caught unhandled exception in main loop: " << e.what(), );
	}

	return 0;
}
