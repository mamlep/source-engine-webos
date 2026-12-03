//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: 
//
// $NoKeywords: $
//
//===========================================================================//


#include "render_pch.h"
#include "vgui_baseui_interface.h"
#include "gl_shader.h"
#include "const.h"
#include "gl_cvars.h"
#include "gl_lightmap.h"
#include "decal_private.h"
#include "gl_model_private.h"
#include "r_local.h"
#include "materialproxyfactory.h"
#include "enginestats.h"
#include "editor_sendcommand.h"
#include "gl_matsysiface.h"
#include "vmodes.h"
#include "materialsystem/imaterialsystemhardwareconfig.h"
#include "tier1/strtools.h"
#include "filesystem.h"
#include "traceinit.h"
#include "sys_dll.h"
#include "tier0/icommandline.h"
#include "materialsystem/idebugtextureinfo.h"
#include "common.h"
#include "iregistry.h"
#include "materialsystem/materialsystem_config.h"
#include "ivideomode.h"
#include "modes.h"
#include "ivideomode.h"
#include "tier2/tier2.h"

#include "igame.h"

// memdbgon must be the last include file in a .cpp file!!!
#include "tier0/memdbgon.h"

static CMaterialProxyFactory s_MaterialProxyFactory;


//-----------------------------------------------------------------------------
// Connects to other
//-----------------------------------------------------------------------------
static void Shader_ConnectOtherMatSysInterfaces( )
{
	// NOTE: These two interfaces have been connected in the tier2 library
	if ( !g_pMaterialSystemHardwareConfig )
	{
		Shader_Disconnect();
		Sys_Error( "Could not get the material system hardware config interface! (2)" );
	}
	if ( !g_pMaterialSystemDebugTextureInfo )
	{
		Shader_Disconnect();
		Sys_Error( "Could not get the debug texture info interface!" );
	}
}


//-----------------------------------------------------------------------------
// Connect to interfaces we need
//-----------------------------------------------------------------------------
bool Shader_Connect( bool bSetProxyFactory )
{
	if ( !materials )
		return false;

	int nAdapter = CommandLine()->ParmValue( "-adapter", 0 );
	int nModeFlags = MATERIAL_INIT_ALLOCATE_FULLSCREEN_TEXTURE;
	if ( CommandLine()->FindParm( "-ref" ) )
	{
		nModeFlags |= MATERIAL_INIT_REFERENCE_RASTERIZER;
	}

	materials->SetAdapter( nAdapter, nModeFlags );
	if ( bSetProxyFactory )
		materials->SetMaterialProxyFactory( &s_MaterialProxyFactory );

	Shader_ConnectOtherMatSysInterfaces( );
	return g_pMaterialSystemHardwareConfig && g_pMaterialSystemDebugTextureInfo;
}


//-----------------------------------------------------------------------------
// Connect to interfaces we need
//-----------------------------------------------------------------------------
void Shader_Disconnect( void )
{
}



#ifndef SWDS

void Shader_SwapBuffers( void )
{
	WEBOS_PHASE( "SwapBuffers" );
	assert( materials );
#ifdef PLATFORM_WEBOS
	{
		extern void WebOS_PanelHzFrame();
		WebOS_PanelHzFrame();	// webos_panelrate.cpp

		// Every present of the engine comes through here. Frames with nothing to show (no world, no menu) are not
		// presented, so the last picture stays on screen instead of black frames.
		extern bool scr_drawloading;
		extern bool g_bWebOSKeepFrameThisLoad;	// gl_screen.cpp: this load began in-game (game UI down)
		extern bool WebOS_ClientInLevel();
		extern bool WebOS_ClientConnectedNotActive();
		static ConVarRef webos_load_keep_frame( "webos_load_keep_frame" );
		const bool bKeepFrames = webos_load_keep_frame.IsValid() && webos_load_keep_frame.GetBool();

		// an in-game level load, from its start to its end
		if ( scr_drawloading && g_bWebOSKeepFrameThisLoad )
			return;

		// Start-up hold: present nothing until the menu map is in and has drawn its first frame (which holds the
		// shader warm-up), so the launcher's splash and then DrawStartupGraphic stay up. Without a menu map the hold
		// ends after 30 frames with no load running.
		static bool s_bStartupHold = true;
		static int s_nIdleFrames = 0, s_nLevelFrames = 0;
		if ( s_bStartupHold )
		{
			if ( webos_load_keep_frame.IsValid() && !webos_load_keep_frame.GetBool() )
				;	// hold disabled
			else if ( WebOS_ClientInLevel() )
			{
				if ( ++s_nLevelFrames < 2 )
					return;
			}
			else if ( scr_drawloading || WebOS_ClientConnectedNotActive() )
			{
				s_nIdleFrames = 0;
				return;
			}
			else if ( ++s_nIdleFrames <= 30 )
				return;
			s_bStartupHold = false;
			printf( "LOADFRAME start-up hold ended at %.2f (in a level: %d)\n", Plat_FloatTime(), (int)WebOS_ClientInLevel() );
			extern void WebOS_UpdateSplash();
			WebOS_UpdateSplash();	// cl_main.cpp: pick the next launch's background and splash
		}

		// a map change from inside a level: the frame after the disconnect, before the load begins (no level, no menu)
		if ( bKeepFrames && !WebOS_ClientInLevel() && !EngineVGui()->IsGameUIVisible() )
			return;
		// after the loading screen closed, until the client is in the new level (the game UI may still report
		// itself visible): keep the loading screen
		if ( bKeepFrames && !scr_drawloading && WebOS_ClientConnectedNotActive() )
			return;
	}
	{
		// webos_flip_test <s>: for s seconds, every presented frame is one flat grey, alternating dark / mid. If the
		// panel shows every flip the screen looks an even grey; if it drops every other flip it looks flat dark or mid.
		static ConVar webos_flip_test( "webos_flip_test", "0", 0, "webOS test: alternate dark / mid grey full-screen frames for <seconds>" );
		static double s_flFlipTestEnd = 0.0;
		static int s_nFlipTestFrame = 0;
		if ( webos_flip_test.GetFloat() > 0.0f )
		{
			s_flFlipTestEnd = Plat_FloatTime() + MIN( webos_flip_test.GetFloat(), 15.0f );
			webos_flip_test.SetValue( 0 );
			printf( "WEBOS flip test: on for %.0f s\n", s_flFlipTestEnd - Plat_FloatTime() );
		}
		if ( s_flFlipTestEnd != 0.0 )
		{
			if ( Plat_FloatTime() < s_flFlipTestEnd )
			{
				// every 240th frame repeats the previous grey: shifts the phase every ~2 s at 120 Hz, so a panel that
				// drops every other flip steps between dark and mid every 2 s instead of looking even
				static int s_nPhase = 0;
				if ( s_nFlipTestFrame % 240 == 239 )
					s_nPhase ^= 1;
				const unsigned char v = ( ( s_nFlipTestFrame++ + s_nPhase ) & 1 ) ? 96 : 32;
				CMatRenderContextPtr pRenderContext( materials );
				pRenderContext->ClearColor3ub( v, v, v );
				pRenderContext->ClearBuffers( true, false );
			}
			else
			{
				printf( "WEBOS flip test: off after %d frames\n", s_nFlipTestFrame );
				s_flFlipTestEnd = 0.0;
				s_nFlipTestFrame = 0;
			}
		}
	}
#endif
	materials->SwapBuffers();
}

//-----------------------------------------------------------------------------
// Purpose: 
//-----------------------------------------------------------------------------
void Shader_BeginRendering ( void )
{
	// FIXME:
//	vid.width  = window_rect.width;
//	vid.height = window_rect.height;
}
#endif
