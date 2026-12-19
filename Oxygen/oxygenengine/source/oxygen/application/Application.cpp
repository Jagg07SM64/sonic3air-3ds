/*
*	Part of the Oxygen Engine / Sonic 3 A.I.R. software distribution.
*	Copyright (C) 2017-2026 by Eukaryot
*
*	Published under the GNU GPLv3 open source software license, see license.txt
*	or https://www.gnu.org/licenses/gpl-3.0.en.html
*/

#include "oxygen/pch.h"
#if defined(PLATFORM_3DS)
	#include "oxygen/drawing/software/Video3DS.h"
#endif
#include "oxygen/application/Application.h"
#include "oxygen/application/Configuration.h"
#include "oxygen/application/GameLoader.h"
#include "oxygen/application/audio/AudioOutBase.h"
#include "oxygen/application/audio/AudioPlayer.h"
#include "oxygen/application/gameview/GameView.h"
#include "oxygen/application/input/ControlsIn.h"
#include "oxygen/application/input/InputManager.h"
#include "oxygen/application/menu/GameSetupScreen.h"
#include "oxygen/application/menu/OxygenMenu.h"
#include "oxygen/application/overlays/BackdropView.h"
#include "oxygen/application/overlays/CheatSheetOverlay.h"
#include "oxygen/application/overlays/DebugLogView.h"
#include "oxygen/application/overlays/DebugSidePanel.h"
#include "oxygen/application/overlays/MemoryHexView.h"
#include "oxygen/application/overlays/ProfilingView.h"
#include "oxygen/application/overlays/SaveStateMenu.h"
#include "oxygen/application/overlays/TouchControlsOverlay.h"
#include "oxygen/application/video/VideoOut.h"
#include "oxygen/engine/EngineMain.h"
#include "oxygen/engine/modding/ModManager.h"
#include "oxygen/menu/imgui/ImGuiIntegration.h"
#include "oxygen/helper/Logging.h"
#include "oxygen/helper/Profiling.h"
#include "oxygen/network/EngineServerClient.h"
#include "oxygen/network/crowdcontrol/CrowdControlClient.h"
#include "oxygen/platform/CommandForwarder.h"
#include "oxygen/platform/PlatformFunctions.h"
#include "oxygen/simulation/GameRecorder.h"
#include "oxygen/simulation/LogDisplay.h"
#include "oxygen/simulation/PersistentData.h"
#include "oxygen/simulation/Simulation.h"
#if defined(SUPPORT_IMGUI)
	#include "oxygen/menu/devmode/DevModeMainWindow.h"
#endif


static const float MOUSE_HIDE_TIME = 1.0f;	// Seconds until mouse cursor gets hidden after last movement


Application::Application() :
	GuiBase("Application"),
	mGameLoader(new GameLoader()),
	mSimulation(new Simulation()),
	mSaveStateMenu(new SaveStateMenu())
{
	if (hasVirtualGamepad())
	{
		mTouchControlsOverlay = new TouchControlsOverlay();
		InputManager::instance().enableTouchInput(true);
	}

	// Register profiling region IDs
	Profiling::startup();
	Profiling::registerRegion(ProfilingRegion::SIMULATION,			 "Simulation",	Color(1.0f, 1.0f, 0.0f));
	Profiling::registerRegion(ProfilingRegion::SIMULATION_USER_CALL, "User Calls",	Color(0.7f, 0.7f, 0.0f));
	Profiling::registerRegion(ProfilingRegion::AUDIO,				 "Audio",		Color::RED);
	Profiling::registerRegion(ProfilingRegion::RENDERING,			 "Rendering",	Color::BLUE);
	Profiling::registerRegion(ProfilingRegion::GUI_RENDER,			 "Gui Render",	Color(0.3f, 0.3f, 1.0f));
	Profiling::registerRegion(ProfilingRegion::DRAW_EXEC,			 "Draw Exec",	Color(0.0f, 0.0f, 0.6f));
	Profiling::registerRegion(ProfilingRegion::FRAMESYNC,			 "Frame Sync",	Color(0.3f, 0.3f, 0.3f));
	Profiling::registerRegion(ProfilingRegion::PRESENT,				 "Present",		Color(0.5f, 0.5f, 0.5f));

	mApplicationTimer.start();
}

Application::~Application()
{
#if defined(SUPPORT_IMGUI)
	// This will also shutdown ImGui itself
	ImGuiManager::instance().clearProviders();
#endif

	EngineServerClient::instance().shutdownClient();

	delete mGameLoader;
	delete mSaveStateMenu;
	delete mSimulation;

	Sockets::shutdownSockets();
}

void Application::initialize()
{
	GuiBase::initialize();

#if defined(PLATFORM_3DS)
	// New 3DS: Generate the audio on core 2, which the game doesn't use otherwise (the audio takes 6 ms or more per frame, with spikes up to 35 ms)
	//  -> Falls back to doing it on the game thread if core 2 can't be used, or with "audio_thread=0" in "video.cfg"
	{
		const bool useAudioThread = Video3DS::config().mAudioThread && Video3DS::isCore2Usable();
		Configuration::instance().mAudio.mUseAudioThreading = useAudioThread;
		if (FILE* logFile = fopen("perf.log", "a"))
		{
			fprintf(logFile, "audio generation: %s\n", useAudioThread ? "own thread on core 2" : "game thread");
			fclose(logFile);
		}
	}
#endif

	if (nullptr == mGameView)
	{
		RMX_LOG_INFO("Adding game view");
		mGameView = new GameView(*mSimulation);
		addChild(*mGameView);
		mBackdropView = &createChild<BackdropView>();
	}

	mWindowMode = (WindowMode)Configuration::instance().mWindowMode;

	if (EngineMain::getDelegate().useDeveloperFeatures())
	{
		RMX_LOG_INFO("Adding debug views");
		mDebugSidePanel = &createChild<DebugSidePanel>();
		createChild<MemoryHexView>();
		createChild<DebugLogView>();

	#if defined(SUPPORT_IMGUI)
		ImGuiManager::instance().getOrAddImGuiContentProvider<DevModeMainWindow>(0);
	#endif
	}

	mProfilingView = &createChild<ProfilingView>();
	mCheatSheetOverlay = &createChild<CheatSheetOverlay>();

	mOxygenMenu = &createChild<OxygenMenu>();

	if (nullptr != mTouchControlsOverlay && nullptr == mTouchControlsOverlay->getParent())
	{
		mTouchControlsOverlay->buildTouchControls();
		addChild(*mTouchControlsOverlay);
	}

	// Font
	mLogDisplayFont.setSize(15.0f);
	mLogDisplayFont.addFontProcessor(std::make_shared<ShadowFontProcessor>(Vec2i(1, 1), 1.0f));

	RMX_LOG_INFO("Application initialization complete");
}

void Application::deinitialize()
{
	RMX_LOG_INFO("");
	RMX_LOG_INFO("--- SHUTDOWN ---");

	// Destroy game app here already, instead of using the auto-deletion of children
	if (nullptr != mGameApp)
	{
		deleteChild(*mGameApp);
		mGameApp = nullptr;
	}

	EngineMain::getDelegate().shutdownGame();

	// Stop all sounds and especially streaming of emulated sounds before simulation shutdown
	EngineMain::instance().getAudioOut().getAudioPlayer().clearPlayback();
	mSimulation->shutdown();

	// Update display index, in case the window was moved meanwhile
	updateWindowDisplayIndex();
}

void Application::beginFrame()
{
	// Change render method if requested
	if (mPendingRenderMethod.has_value())
	{
		EngineMain::instance().switchToRenderMethod(*mPendingRenderMethod);
		mPendingRenderMethod.reset();
	}

	// Handle text input
	{
		// Start or stop text input from SDL
		//  -> The start call is required to even get any "textinput" callbacks
		//  -> On devices that support it (like Android), active text input will also bring up the virtual keyboard
	#ifdef RMX_USE_SDL3
		SDL_Window* window = &EngineMain::instance().getSDLWindow();
		if (mRequestActiveTextInput != SDL_TextInputActive(window))
		{
			if (mRequestActiveTextInput)
				SDL_StartTextInput(window);
			else
				SDL_StopTextInput(window);
		}
	#else
		if (mRequestActiveTextInput != (bool)SDL_IsTextInputActive())
		{
			if (mRequestActiveTextInput)
				SDL_StartTextInput();
			else
				SDL_StopTextInput();
		}
	#endif

		// Reset for next frame, so text input gets deactivated if nobody requests it again
		mRequestActiveTextInput = false;
	}

	GuiBase::beginFrame();
}

void Application::endFrame()
{
	GuiBase::endFrame();
}

void Application::sdlEvent(const SDL_Event& ev)
{
	GuiBase::sdlEvent(ev);

	//RMX_LOG_INFO("SDL event: type = " << ev.type);

	mImGuiIntegration.processSdlEvent(ev);

	// Inform input manager as well
	if (ev.type == SDL_KEYDOWN || ev.type == SDL_KEYUP)		// TODO: Also add joystick events?
	{
		InputManager::instance().injectSDLInputEvent(ev);
	}

	// Handle events that FTX doesn't
	switch (ev.type)
	{
	#ifdef RMX_USE_SDL3
		case SDL_EVENT_WINDOW_FOCUS_LOST:
		{
			if (ev.window.windowID == SDL_GetWindowID(&EngineMain::instance().getSDLWindow()))
			{
				EngineMain::getDelegate().onApplicationLostFocus();
			}
			break;
		}
	#else
		case SDL_WINDOWEVENT:
		{
			if (ev.window.windowID == SDL_GetWindowID(&EngineMain::instance().getSDLWindow()))
			{
				switch (ev.window.event)
				{
					case SDL_WINDOWEVENT_FOCUS_LOST:
					{
						EngineMain::getDelegate().onApplicationLostFocus();
						break;
					}
				}
			}
			break;
		}
	#endif

		case SDL_APP_WILLENTERBACKGROUND:
		{
			EngineMain::getDelegate().onApplicationLostFocus();
			break;
		}

		case SDL_JOYDEVICEADDED:
		{
			if (SDL_GetTicks() > 5000)
			{
				LogDisplay::instance().setLogDisplay("New game controller found");
				InputManager::instance().rescanRealDevices();
			}
			break;
		}

		case SDL_JOYDEVICEREMOVED:
		{
			if (SDL_GetTicks() > 5000)
			{
				LogDisplay::instance().setLogDisplay("Game controller was disconnected");
				InputManager::instance().rescanRealDevices();
			}
			break;
		}
	}
}

void Application::keyboard(const rmx::KeyboardEvent& ev)
{
	// Debug only
	//RMX_LOG_INFO(*String(0, "Keyboard event: key=0x%08x, scancode=0x%04x", ev.key, ev.scancode));

	if (mPausedByFocusLoss)
	{
		if (ev.state)
		{
			setPausedByFocusLoss(false);
		}
		return;
	}

	if (mImGuiIntegration.isCapturingKeyboard())
	{
		FTX::System->consumeCurrentEvent();
	}

	GuiBase::keyboard(ev);

	if (FTX::System->wasEventConsumed())
		return;

	if (ev.state)
	{
		if (FTX::keyState(SDLK_LALT) || FTX::keyState(SDLK_RALT))
		{
			// Alt pressed
			if (!ev.repeat)
			{
				// No key repeat for these
				switch (ev.key)
				{
					case SDLK_RETURN:
					{
						if (FTX::keyState(SDLK_LSHIFT))
						{
							setUnscaledWindow();
						}
						else
						{
							toggleFullscreen();
						}
						break;
					}

					case 'p':
					{
						Configuration::instance().mPerformanceDisplay = (Configuration::instance().mPerformanceDisplay + 1) % 3;
						break;
					}

					case 'r':
					{
						// Not available for normal users, as this would crash the application if OpenGL is not supported
						if (EngineMain::getDelegate().useDeveloperFeatures())
						{
							updateWindowDisplayIndex();
							const Configuration::RenderMethod newRenderMethod = (Configuration::instance().mRenderMethod == Configuration::RenderMethod::SOFTWARE) ? Configuration::RenderMethod::OPENGL_SOFT :
																				(Configuration::instance().mRenderMethod == Configuration::RenderMethod::OPENGL_SOFT) ? Configuration::RenderMethod::OPENGL_FULL : Configuration::RenderMethod::SOFTWARE;
							setPendingRenderMethod(newRenderMethod);
							LogDisplay::instance().setLogDisplay((newRenderMethod == Configuration::RenderMethod::SOFTWARE) ? "Switched to pure software renderer" :
																 (newRenderMethod == Configuration::RenderMethod::OPENGL_SOFT) ? "Switched to opengl-soft renderer" : "Switched to opengl-full renderer");
						}
						break;
					}

					case SDLK_END:
					{
						if (FTX::keyState(SDLK_RSHIFT))
						{
							// Intentional crash by null pointer exception when pressing Alt + RShift + End
							int* ptr = reinterpret_cast<int*>(mRemoveChild);	// This is usually a null pointer at this point
							*ptr = 0;
						}
					}
				}
			}
		}
		else
		{
			// Alt not pressed
			if (!ev.repeat)
			{
				// No key repeat for these
				switch (ev.key)
				{
					case SDLK_F1:
					{
						if (FTX::keyState(SDLK_LSHIFT) && EngineMain::getDelegate().useDeveloperFeatures())
						{
							PlatformFunctions::openFileExternal(L"config.json");
						}
					#ifdef SUPPORT_IMGUI
						else if (EngineMain::getDelegate().useDeveloperFeatures())
						{
							DevModeMainWindow* devModeMainWindow = ImGuiManager::instance().getImGuiContentProvider<DevModeMainWindow>();
							if (nullptr != devModeMainWindow)
							{
								devModeMainWindow->setIsWindowOpen(!devModeMainWindow->getIsWindowOpen());
							}
						}
					#endif
						else
						{
							mCheatSheetOverlay->toggle();
						}
						break;
					}

					case SDLK_F2:
					{
						triggerGameRecordingSave();
						break;
					}

					case SDLK_F3:
					{
						const InputManager::RescanResult result = InputManager::instance().rescanRealDevices();
						LogDisplay::instance().setLogDisplay(String(0, "Re-scanned connected game controllers: %d found", result.mGamepadsFound));
						break;
					}

					case SDLK_F4:
					{
						const bool switched = ControlsIn::instance().switchGamepads();
						LogDisplay::instance().setLogDisplay(switched ? "Switched gamepads (switched)" : "Switched gamepads (original)");
						break;
					}

					case SDLK_F5:
					{
						// Save state menu
						if (EngineMain::getDelegate().useDeveloperFeatures())
						{
							if (!mSaveStateMenu->isActive() && mSimulation->isRunning())
							{
								addChild(*mSaveStateMenu);
								mSaveStateMenu->init(false);
								mSimulation->setSpeed(0.0f);
							}
						}
						break;
					}

					case SDLK_F8:
					{
						// This feature is hidden in non-developer environment -- you have to press right (!) shift as well
						if (EngineMain::getDelegate().useDeveloperFeatures() || FTX::keyState(SDLK_RSHIFT))
						{
							// Load state menu
							if (!mSaveStateMenu->isActive() && mSimulation->isRunning())
							{
								addChild(*mSaveStateMenu);
								mSaveStateMenu->init(true);
								mSimulation->setSpeed(0.0f);
							}
						}
						break;
					}

					case SDLK_PRINTSCREEN:
					{
						// Saving a screenshot to disk is meant to be developer-only, as the "getScreenshot" call can crash the application for some users
						//  (Yes, I had this active for everyone in the early days of S3AIR)
						if (EngineMain::getDelegate().useDeveloperFeatures() && nullptr != mGameView)
						{
							const std::string filename = "screenshot_" + rmx::getTimestampStringForFilename() + ".bmp";
							Bitmap bitmap;
							mGameView->getScreenshot(bitmap);
							bitmap.save(String(filename).toStdWString());
							LogDisplay::instance().setLogDisplay("Screenshot saved as \"" + filename + "\"");
						}
						break;
					}

				#ifdef DEBUG
					case 'r':
					{
						// Only for debugging visual differences between hardware and software renderers
						if (Configuration::instance().mRenderMethod != Configuration::RenderMethod::SOFTWARE)
						{
							const Configuration::RenderMethod newRenderMethod = (Configuration::instance().mRenderMethod == Configuration::RenderMethod::OPENGL_SOFT) ? Configuration::RenderMethod::OPENGL_FULL : Configuration::RenderMethod::OPENGL_SOFT;
							setPendingRenderMethod(newRenderMethod);
							LogDisplay::instance().setLogDisplay((newRenderMethod == Configuration::RenderMethod::OPENGL_SOFT) ? "Switched to opengl-soft renderer" : "Switched to opengl-full renderer");
						}
						break;
					}
				#endif
				}
			}

			// Key repeat is fine for these
			switch (ev.key)
			{
				case SDLK_KP_PLUS:
				case SDLK_KP_MINUS:
				{
					int volume = roundToInt(Configuration::instance().mAudio.mMasterVolume * 100.0f);
					volume = clamp((ev.key == SDLK_KP_PLUS) ? volume + 5 : volume - 5, 0, 100);
					Configuration::instance().mAudio.mMasterVolume = (float)volume / 100.0f;
					LogDisplay::instance().setLogDisplay(String(0, "Audio volume: %d%%", volume));
					break;
				}

				case SDLK_KP_DIVIDE:
				case SDLK_KP_MULTIPLY:
				{
					// Resolution changes are potentially game breaking, hence developer-only
					if (EngineMain::getDelegate().useDeveloperFeatures())
					{
						VideoOut& videoOut = VideoOut::instance();
						uint32 width = videoOut.getScreenWidth();
						uint32 height = videoOut.getScreenHeight();

						width += (ev.key == SDLK_KP_MULTIPLY) ? 16 : -16;
						width = clamp(width, 320, 496);
						height = 224;

						videoOut.setScreenSize(width, height);
						LogDisplay::instance().setLogDisplay("Changed render resolution to " + std::to_string(width) + " x " + std::to_string(height) + " pixels");
					}
					break;
				}
			}
		}
	}
}

void Application::mouse(const rmx::MouseEvent& ev)
{
	if (mImGuiIntegration.isCapturingMouse())
	{
		FTX::System->consumeCurrentEvent();
	}

	GuiBase::mouse(ev);
}

void Application::update(float timeElapsed)
{
	if (mIsVeryFirstFrameForLogging)
	{
		RMX_LOG_INFO("Start of first application update call");
	}

	// ImGui frame start must be done here (instead of at the start of "render"), to ensure that the mouse capturing flag is set correctly
	//  -> This is particularly relevant for touch input, where we would miss the first touch into an ImGui window and falsely pass it to the touch overlay
	mImGuiIntegration.startFrame();
	if (mImGuiIntegration.isCapturingMouse() || mImGuiIntegration.isCapturingKeyboard() || mImGuiIntegration.hasBlockingImGuiWindow())
	{
		FTX::System->consumeCurrentEvent();
	}

	// Global slow motion for debugging menu transitions etc.
	const bool isDeveloperMode = EngineMain::getDelegate().useDeveloperFeatures();
	if (isDeveloperMode && FTX::keyState(SDLK_RSHIFT))
	{
		timeElapsed /= 10.0f;
	}

	// Update loading
	if (mGameLoader->isLoading())
	{
		// Work in progress here
	#if defined(DEBUG)
		if (nullptr == mGameSetupScreen)
		{
			mGameSetupScreen = &mGameView->createChild<GameSetupScreen>();
		}
	#endif

		updateLoading();
	}
	else
	{
		if (nullptr != mGameSetupScreen)
		{
			mGameView->deleteChild(*mGameSetupScreen);
			mGameSetupScreen = nullptr;
		}
	}

	// Update engine server client and netplay
	EngineServerClient::instance().updateClient(timeElapsed);

	// Update command forwarder
	CommandForwarder::instance().update(timeElapsed);

	// Update drawer
	EngineMain::instance().getDrawer().updateDrawer(timeElapsed);

	// Update input
	InputManager::instance().updateInput(timeElapsed);

	if (mPausedByFocusLoss)
	{
		if (InputManager::instance().anythingPressed())
		{
			setPausedByFocusLoss(false);
		}

		// Skip the rest
		return;
	}

	// Update simulation
	Profiling::pushRegion(ProfilingRegion::SIMULATION);
	mSimulation->update(timeElapsed);
	Profiling::popRegion(ProfilingRegion::SIMULATION);

	// Update systems
	CrowdControlClient::instance().updateConnection(timeElapsed);

	// Update game
	EngineMain::getDelegate().updateGame(timeElapsed);

	// Update audio
	Profiling::pushRegion(ProfilingRegion::AUDIO);
	EngineMain::instance().getAudioOut().realtimeUpdate(timeElapsed);
	Profiling::popRegion(ProfilingRegion::AUDIO);

	if (isDeveloperMode)
	{
		// Update debugging stuff
		Profiling::pushRegion(ProfilingRegion::SIMULATION);
		mSimulation->refreshDebugging();
		Profiling::popRegion(ProfilingRegion::SIMULATION);
	}

	// GUI
	LogDisplay& logDisplay = LogDisplay::instance();
	logDisplay.mLogDisplayTimeout = std::max(logDisplay.mLogDisplayTimeout - std::min(timeElapsed, 0.1f), 0.0f);

	mGameView->earlyUpdate(timeElapsed);
	GuiBase::update(timeElapsed);

	// Any GUI element blocked input, inject that as an ignore for in-game controls
	if (FTX::System->wasEventConsumed())
	{
		ControlsIn::instance().setAllIgnores();
	}

	if (nullptr != mRemoveChild)
	{
		removeChild(*mRemoveChild);
		mRemoveChild = nullptr;
	}

	if (FTX::mouseRel() != Vec2i() || FTX::mouseState(rmx::MouseButton::Left) || FTX::mouseState(rmx::MouseButton::Right) || mImGuiIntegration.isCapturingMouse())
	{
		mMouseHideTimer = 0.0f;
		SDL_ShowCursor(1);
	}
	else if (mMouseHideTimer < MOUSE_HIDE_TIME)
	{
		mMouseHideTimer += timeElapsed;
		if (mMouseHideTimer >= MOUSE_HIDE_TIME)
			SDL_ShowCursor(0);
	}

	// Update persistent data
	PersistentData::instance().updatePersistentData();

	if (mIsVeryFirstFrameForLogging)
	{
		RMX_LOG_INFO("End of first application render call");
	}
}

void Application::render()
{
	Profiling::pushRegion(ProfilingRegion::RENDERING);

	if (mIsVeryFirstFrameForLogging)
	{
		RMX_LOG_INFO("Start of first application render call");
	}

	if (mImGuiIntegration.isCapturingMouse())
	{
		FTX::System->consumeCurrentEvent();
	}

	Drawer& drawer = EngineMain::instance().getDrawer();
	drawer.setupRenderWindow(&EngineMain::instance().getSDLWindow());

	if (mImGuiIntegration.hasBlockingImGuiWindow())
	{
		mPausedByFocusLoss = false;
	}
	else
	{
		Profiling::pushRegion(ProfilingRegion::GUI_RENDER);
		GuiBase::render();
		Profiling::popRegion(ProfilingRegion::GUI_RENDER);

		// TODO: This gets called too late
		mBackdropView->setGameViewRect(mGameView->getGameViewportRect());

		// Show log display output
		{
			LogDisplay& logDisplay = LogDisplay::instance();

			if (!logDisplay.mModeDisplayString.empty())
			{
				const Recti rect(0, 0, FTX::screenWidth(), 26);
				drawer.drawRect(rect, Color(0.4f, 0.4f, 0.4f, 0.4f));
				drawer.printText(mLogDisplayFont, Vec2i(5, 5), logDisplay.mModeDisplayString);
			}

			if (logDisplay.mLogDisplayTimeout > 0.0f)
			{
				drawer.printText(mLogDisplayFont, Vec2i(5, FTX::screenHeight() - 25), logDisplay.mLogDisplayString, 1, Color(1.0f, 1.0f, 1.0f, saturate(logDisplay.mLogDisplayTimeout / 0.25f)));
			}

			if (!logDisplay.mLogErrorStrings.empty())
			{
				Vec2i pos(5, FTX::screenHeight() - 30 - (int)logDisplay.mLogErrorStrings.size() * 20);
				for (const String& error : logDisplay.mLogErrorStrings)
				{
					drawer.printText(mLogDisplayFont, pos, error, 1, Color(1.0f, 0.2f, 0.2f));
					pos.y += 20;
				}
			}
		}

		if (mPausedByFocusLoss)
		{
			drawer.drawRect(FTX::screenRect(), Color(0.0f, 0.0f, 0.0f, 0.8f));

		#if defined(PLATFORM_ANDROID) || defined(PLATFORM_WEB) || defined(PLATFORM_IOS)
			constexpr uint64 key = rmx::constMurmur2_64("auto_pause_text_tap");
		#else
			constexpr uint64 key = rmx::constMurmur2_64("auto_pause_text_key");
		#endif
			const float scale = (float)(FTX::screenHeight() / 160);		// A bit larger than the usual upscaled pixel size
			drawer.drawSprite(FTX::screenSize() / 2, key, Color(0.3f, 1.0f, 1.0f), Vec2f(scale));
		}
	}

	Profiling::pushRegion(ProfilingRegion::DRAW_EXEC);
	drawer.performRendering();
	Profiling::popRegion(ProfilingRegion::DRAW_EXEC);

	mImGuiIntegration.buildContents();
	mImGuiIntegration.endFrame();

	// Needed only for precise profiling
	//glFinish();

	Profiling::popRegion(ProfilingRegion::RENDERING);

	// Update profiling data & explicit buffer swap
	{
		Profiling::pushRegion(ProfilingRegion::FRAMESYNC);

		const double currentTime = mApplicationTimer.getSecondsSinceStart() * 1000.0;
		double tickLengthMilliseconds = 1000.0 / (double)mSimulation->getSimulationFrequency();
	#if defined(PLATFORM_3DS)
		// Frame rate limit from "video.cfg" (30 or 60); the simulation keeps running at its normal speed, it just does two steps per frame at 30 fps
		tickLengthMilliseconds = 1000.0 / (double)Video3DS::config().mFpsLimit;
	#endif
		const bool usingFramecap = (drawer.getType() != Drawer::Type::OPENGL || Configuration::instance().mFrameSync != Configuration::FrameSyncType::VSYNC_ON) && (Configuration::instance().mFrameSync != Configuration::FrameSyncType::FRAME_INTERPOLATION);
		if (usingFramecap)
		{
			double delay = mNextRefreshTime - currentTime;
			if (delay < 0.0 || delay > tickLengthMilliseconds)
			{
				// No delay in these cases
				mNextRefreshTime = currentTime + tickLengthMilliseconds;
			}
			else
			{
				mNextRefreshTime += tickLengthMilliseconds;
				PlatformFunctions::preciseDelay(delay);
			}
		}
		else
		{
			// Rely on V-Sync, but still use a minimum delay in case it's off
			double delay = tickLengthMilliseconds - Profiling::getRootRegion().mTimer.getAccumulatedSeconds() * 1000.0;
			if (delay >= 1.0)
			{
				SDL_Delay(1);	// No precise timing should be needed here
			}
		}

		if (mIsVeryFirstFrameForLogging)
		{
			RMX_LOG_INFO("First present screen call");
		}

		Profiling::pushRegion(ProfilingRegion::PRESENT);
		drawer.presentScreen();
		Profiling::popRegion(ProfilingRegion::PRESENT);

	#if 0
		// Use a glFinish or glFlush here...?
		//  -> PRO
		//     - glFinish (but not glFlush) helps to give a precise measurement of frame sync time on Windows
		//     - It also prevents stutters (at least one when the first sound effect gets played, for whatever reason that happens)
		//  -> CONTRA
		//     - I previously found that glFinish seems to produce double output of the same frame here and there, but only when combined with the glFinish call above
		//     - glFinish introduces performance issues on Android and potentially on weak machines in general (the more lightweight glFlush does not)
		//  -> Conclusion:
		//     - Better leave both out; glFinish is too expensive, and glFlush doesn't really have much of an effect
		glFinish();
	#endif

		Profiling::popRegion(ProfilingRegion::FRAMESYNC);
		Profiling::nextFrame(mSimulation->getFrameNumber());

	#if defined(PLATFORM_3DS)
		// Write performance numbers to "perf.log" in the game folder on the SD card (about every 3 seconds), to find out where the time goes
		{
			static int framesSinceLog = 0;
			if (++framesSinceLog >= 90)
			{
				framesSinceLog = 0;
				if (FILE* logFile = fopen("perf.log", "a"))
				{
					const Profiling::Region& root = Profiling::getRootRegion();
					fprintf(logFile, "frame=%.1fms (%.1f fps)  sims/s=%.1f |", root.mAverageTime * 1000.0, 1.0 / std::max(0.0001, root.mAverageTime), Profiling::getAdditionalData().mAverageSimulationsPerSecond);
					std::vector<std::pair<Profiling::Region*, int>> regions;
					Profiling::listRegionsRecursive(regions);
					for (const auto& pair : regions)
					{
						double maxTime = 0.0;
						for (const Profiling::Region::Frame& frame : pair.first->mFrameTimes)
							maxTime = std::max(maxTime, frame.mInclusiveTime);
						fprintf(logFile, " %s=%.1f(max %.1f)", pair.first->mName.c_str(), pair.first->mAverageTime * 1000.0, maxTime * 1000.0);
					}
					// Draw commands by type: milliseconds per frame (and number of commands per frame)
					{
						static const char* const NAMES[16] = { "undef", "windowTarget", "target", "rect", "upscaledRect", "sprite", "spriteRect", "mesh", "meshColor", "blend", "sampling", "wrap", "text", "textW", "pushScissor", "popScissor" };
						fprintf(logFile, " || cmds ms/frame:");
						for (int i = 0; i < 16; ++i)
						{
							if (Video3DS::sCommandCount[i] != 0)
								fprintf(logFile, " %s=%.1f(%.0f)", NAMES[i], (double)Video3DS::sCommandTicks[i] * 1000.0 / 268111856.0 / 90.0, (double)Video3DS::sCommandCount[i] / 90.0);
							Video3DS::sCommandTicks[i] = 0;
							Video3DS::sCommandCount[i] = 0;
						}
					}
					fprintf(logFile, "\n");
					fclose(logFile);
				}
			}
		}
	#endif
	}

	if (mIsVeryFirstFrameForLogging)
	{
		RMX_LOG_INFO("End of first application render call");
		RMX_LOG_INFO("Ready to go");
		mIsVeryFirstFrameForLogging = false;
	}
}

void Application::childClosed(GuiBase& child)
{
	if (mSimulation->isRunning())
	{
		mSimulation->setSpeed(mSimulation->getDefaultSpeed());
	}
	mRemoveChild = &child;
}

void Application::setWindowMode(WindowMode windowMode, bool force)
{
	if (mWindowMode == windowMode && !force)
		return;

	SDL_Window* window = FTX::Video->getMainWindow();
	const int displayIndex = updateWindowDisplayIndex();
	
	switch (windowMode)
	{
		default:
		case WindowMode::WINDOWED:
		{
			if (mWindowMode >= WindowMode::FULLSCREEN_DESKTOP)
			{
				// Exit fullscreen first
			#ifdef RMX_USE_SDL3
				SDL_SetWindowFullscreen(window, false);
			#else
				SDL_SetWindowFullscreen(window, 0);
			#endif
			}

			SDL_SetWindowSize(window, Configuration::instance().mWindowSize.x, Configuration::instance().mWindowSize.y);
			SDL_SetWindowPosition(window, SDL_WINDOWPOS_CENTERED_DISPLAY(displayIndex), SDL_WINDOWPOS_CENTERED_DISPLAY(displayIndex));
			SDL_SetWindowResizable(window, SDL_TRUE);
			SDL_SetWindowBordered(window, SDL_TRUE);
			break;
		}

		case WindowMode::FULLSCREEN_BORDERLESS:
		{
			if (mWindowMode >= WindowMode::FULLSCREEN_DESKTOP)
			{
				// Exit fullscreen first
			#ifdef RMX_USE_SDL3
				SDL_SetWindowFullscreen(window, false);
			#else
				SDL_SetWindowFullscreen(window, 0);
			#endif
			}

			SDL_Rect rect;
			if (SDL_GetDisplayBounds(displayIndex, &rect) == 0)
			{
				SDL_SetWindowSize(window, rect.w, rect.h);
				SDL_SetWindowPosition(window, rect.x, rect.y);
				SDL_SetWindowResizable(window, SDL_FALSE);
				SDL_SetWindowBordered(window, SDL_FALSE);
			}
			else
			{
			#ifdef RMX_USE_SDL3
				const SDL_DisplayMode* dm = SDL_GetDesktopDisplayMode(displayIndex);
				if (nullptr != dm)
				{
					SDL_SetWindowSize(window, dm->w, dm->h);
					SDL_SetWindowPosition(window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
					SDL_SetWindowResizable(window, false);
					SDL_SetWindowBordered(window, false);
				}
			#else
				SDL_DisplayMode dm;
				if (SDL_GetDesktopDisplayMode(displayIndex, &dm) == 0)
				{
					SDL_SetWindowSize(window, dm.w, dm.h);
					SDL_SetWindowPosition(window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
					SDL_SetWindowResizable(window, SDL_FALSE);
					SDL_SetWindowBordered(window, SDL_FALSE);
				}
			#endif
			}
			break;
		}

		case WindowMode::FULLSCREEN_DESKTOP:
		{
		#ifdef RMX_USE_SDL3
			SDL_SetWindowFullscreenMode(window, nullptr);
			SDL_SetWindowFullscreen(window, true);
		#else
			SDL_SetWindowFullscreen(window, SDL_WINDOW_FULLSCREEN_DESKTOP);
		#endif
			break;
		}

		case WindowMode::FULLSCREEN_EXCLUSIVE:
		{
		#ifdef RMX_USE_SDL3
			const SDL_DisplayID displayID = SDL_GetDisplayForWindow(window);
			if (displayID != 0)
			{
				const SDL_DisplayMode* desktopMode = SDL_GetDesktopDisplayMode(displayID);
				if (nullptr != desktopMode)
				{
					SDL_SetWindowFullscreenMode(window, desktopMode);
					SDL_SetWindowFullscreen(window, true);
				}
			}
		#else
			SDL_SetWindowFullscreen(window, SDL_WINDOW_FULLSCREEN);
		#endif
			break;
		}
	}

	int width, height;
	SDL_GetWindowSize(window, &width, &height);
	FTX::Video->reshape(width, height);

	SDL_ShowCursor(windowMode == WindowMode::WINDOWED);

	mWindowMode = windowMode;
}

void Application::toggleFullscreen()
{
	if (getWindowMode() == WindowMode::WINDOWED)
	{
	#if defined(PLATFORM_LINUX)
		// Under Linux, the fullscreen with desktop resolution works better, so that's the default
		setWindowMode(WindowMode::FULLSCREEN_DESKTOP);
	#else
		setWindowMode(WindowMode::FULLSCREEN_BORDERLESS);
	#endif
	}
	else
	{
		setWindowMode(WindowMode::WINDOWED);
	}
}

void Application::setPendingRenderMethod(Configuration::RenderMethod renderMethod)
{
	// When this is called, don't immediately change the render method, as doing so during "update" or "render" calls might cause issues down the line
	mPendingRenderMethod = renderMethod;
}

void Application::enablePauseOnFocusLoss()
{
	setPausedByFocusLoss(true);
}

void Application::triggerGameRecordingSave()
{
	if (mSimulation->getGameRecorder().isRecording())
	{
		WString filename;
		const uint32 numFrames = mSimulation->saveGameRecording(&filename);
		LogDisplay::instance().setLogDisplay(String(0, "Saved recording of last %d seconds in '%s'", numFrames / 60, *filename.toString()));
	}
}

bool Application::hasKeyboard() const
{
#if defined(PLATFORM_HAS_HARDWARE_KEYBOARD)
	// It should be safe to assume that desktop platforms always have a keyboard
	return true;
#else
	// For other platforms, ask the input manager, as it tracks whether any key was ever pressed
	return InputManager::instance().hasKeyboard();
#endif
}

bool Application::hasVirtualGamepad() const
{
	return (EngineMain::instance().getPlatformFlags() & 0x0002) != 0;
}

void Application::requestActiveTextInput()
{
	mRequestActiveTextInput = true;
}

void Application::onActiveModsChanged()
{
	checkActiveModsUsedFeatures();
}

void Application::processForwardedCommand(std::string_view command)
{
	if (command == "reload-scripts")
	{
		// Reload scripts (just like pressing F11)
		if (EngineMain::getDelegate().useDeveloperFeatures())
		{
			HighResolutionTimer timer;
			timer.start();
			if (mSimulation->triggerFullScriptsReload())
			{
				LogDisplay::instance().setLogDisplay(String(0, "Reloaded scripts in %0.2f sec", timer.getSecondsSinceStart()));
			}
		}
	}
	else
	{
		RMX_ASSERT(false, "Unhandled forwarded command: " << command);
	}
}

void Application::processUrl(std::string_view url)
{
	// TODO...
	RMX_ASSERT(false, "Unhandled received URL: " << url);
}

int Application::updateWindowDisplayIndex()
{
	const int displayIndex = SDL_GetWindowDisplayIndex(FTX::Video->getMainWindow());
	if (displayIndex != -1)
	{
		Configuration::instance().mDisplayIndex = displayIndex;
		return displayIndex;
	}
	return std::max(0, Configuration::instance().mDisplayIndex);
}

void Application::setUnscaledWindow()
{
	// Cycle through the different scaling factors
	Vec2i desktopSize;
	{
		const int displayIndex = updateWindowDisplayIndex();
		SDL_Rect rect;
		if (SDL_GetDisplayBounds(displayIndex, &rect) == 0)
		{
			desktopSize.set(rect.w, rect.h);
		}
		else
		{
		#ifdef RMX_USE_SDL3
			const SDL_DisplayMode* dm = SDL_GetDesktopDisplayMode(displayIndex);
			if (nullptr != dm)
			{
				desktopSize.set(dm->w, dm->h);
			}
		#else
			SDL_DisplayMode dm;
			if (SDL_GetDesktopDisplayMode(displayIndex, &dm) == 0)
			{
				desktopSize.set(dm.w, dm.h);
			}
		#endif
		}
	}

	const Vec2i gameScreenSize = VideoOut::instance().getScreenSize();
	int currentScale = 0;
	{
		const int maxScale = std::min(desktopSize.x / gameScreenSize.x, desktopSize.y / gameScreenSize.y);
		if (getWindowMode() == WindowMode::WINDOWED)
		{
			for (int scale = 1; scale < maxScale; ++scale)
			{
				if (Configuration::instance().mWindowSize == gameScreenSize * scale)
				{
					currentScale = scale;
					break;
				}
			}
		}
	}

	const int newScale = currentScale + 1;
	Configuration::instance().mWindowSize = gameScreenSize * newScale;
	setWindowMode(WindowMode::WINDOWED, true);
}

bool Application::updateLoading()
{
	while (true)
	{
		const GameLoader::UpdateResult updateResult = mGameLoader->updateLoading();
		switch (updateResult)
		{
			case GameLoader::UpdateResult::SUCCESS:
			{
				// The simulation startup may fail, and this should lead to the application not starting at all
				RMX_LOG_INFO("Simulation startup");
				if (!mSimulation->startup())
				{
					RMX_LOG_INFO("Simulation startup failed");

					// TODO: Handle this better
					FTX::System->quit();
					return false;
				}

				// If the application was only started to e.g. perform nativization, then exit now
				if (Configuration::instance().mExitAfterScriptLoading)
				{
					FTX::System->quit();
					return false;
				}

				// Startup game
				EngineMain::getDelegate().startupGame(mSimulation->getEmulatorInterface());

				RMX_LOG_INFO("Adding game app instance");
				mGameApp = &EngineMain::getDelegate().createGameApp();
				addChild(*mGameApp);

				checkActiveModsUsedFeatures();
				break;
			}

			case GameLoader::UpdateResult::FAILURE:
			{
				// TODO: Handle this better
				FTX::System->quit();
				return false;
			}

			default:
				break;
		}

		// Return if no immediate update is requested
		if (updateResult != GameLoader::UpdateResult::CONTINUE_IMMEDIATE)
			break;
	}
	return true;
}

void Application::setPausedByFocusLoss(bool enable)
{
	if (mPausedByFocusLoss != enable)
	{
		mPausedByFocusLoss = enable;
		mSimulation->setRunning(!enable);
	}
}

void Application::checkActiveModsUsedFeatures()
{
	// Check mods for usage of Crowd Control
	const bool usesCrowdControl = ModManager::instance().anyActiveModUsesFeature(rmx::constMurmur2_64("CrowdControl"));
	if (usesCrowdControl)
		CrowdControlClient::instance().startConnection();
	else
		CrowdControlClient::instance().stopConnection();
}
