#include "sys/platform.h"
#include "framework/CmdSystem.h"
#include "framework/Common.h"
#include "framework/CVarSystem.h"
#include "renderer/qray/D3MainMenuConfig.h"
#include "renderer/qray/QrayBackend.h"
#include "renderer/qray/QrayConsole.h"
#include "renderer/qray/QrayScene.h"
#include "ui/ChoiceWindow.h"
#include "ui/QrayMainMenu.h"
#include "ui/SimpleWindow.h"
#include "ui/SliderWindow.h"
#include "ui/UserInterfaceLocal.h"
#include "ui/Window.h"

namespace
{

void SetDrawWinVar( drawWin_t *dw, const char *var, const char *val )
{
	if ( !dw || !var || !val )
	{
		return;
	}
	idWinVar *wv = NULL;
	if ( dw->win )
	{
		wv = dw->win->GetWinVarByName( var );
	}
	else if ( dw->simp )
	{
		wv = dw->simp->GetWinVarByName( var );
	}
	if ( wv )
	{
		wv->Set( val );
		wv->SetEval( false );
	}
}

void SetChildVar( idWindow *root, const char *childName, const char *var, const char *val )
{
	if ( !root || !childName )
	{
		return;
	}
	if ( drawWin_t *dw = root->FindChildByName( childName ) )
	{
		SetDrawWinVar( dw, var, val );
	}
}

QrayMenuCapabilities QueryCaps()
{
	QrayMenuCapabilities caps;
	QrayBackend_QueryMenuCapabilities( &caps.hasFsr4, &caps.hasFsr3, &caps.hasDlss,
	                                   &caps.hasFgFsr4, &caps.hasFgFsr3 );
	return caps;
}

bool NormalizeUpscalerCvar( const QrayMenuCapabilities &caps )
{
	idCVar *up = cvarSystem ? cvarSystem->Find( "r_qrayUpscaler" ) : NULL;
	if ( !up )
	{
		return false;
	}
	const std::string norm = NormalizeQrayUpscalerForCaps( up->GetString(), caps );
	if ( idStr::Icmp( up->GetString(), norm.c_str() ) != 0 )
	{
		up->SetString( norm.c_str() );
		return true;
	}
	return false;
}

} // namespace

void QrayMainMenu_PatchGui( idUserInterfaceLocal *gui )
{
	if ( !gui || !R_UseQuakeRay() )
	{
		return;
	}

	QrayConsole_Init();
	QrayScene_SyncSettings();

	const QrayMenuCapabilities caps = QueryCaps();
	if ( NormalizeUpscalerCvar( caps ) )
	{
		QrayScene_SyncSettings();
	}

	idWindow *desktop = gui->GetDesktop();
	if ( !desktop )
	{
		return;
	}

	SetChildVar( desktop, "OSQuality0", "text", "RT High" );
	SetChildVar( desktop, "OSQuality1", "text", "RT Balanced" );
	SetChildVar( desktop, "OSQuality2", "text", "RT Performance" );
	SetChildVar( desktop, "OSQuality3", "text", "RT Custom" );
	SetChildVar( desktop, "OSBtn1", "text", "Ray Tracing Options" );
	SetChildVar( desktop, "OS4Title", "text", "Exposure Bias" );

	drawWin_t *os4 = desktop->FindChildByName( "OS4Primary" );
	if ( os4 && os4->win )
	{
		if ( idSliderWindow *slider = dynamic_cast<idSliderWindow *>( os4->win ) )
		{
			slider->RebindSlider( "r_qrayExposureBias", -2.0f, 2.0f, 0.1f );
		}
	}

	SetChildVar( desktop, "RDCTitleText", "text", "Ray Tracing Options" );
	SetChildVar( desktop, "RDCBgMain4", "rect", "136 72 444 256" );
	SetChildVar( desktop, "RDCBgMain5", "rect", "136 328 -32 32" );
	SetChildVar( desktop, "RDCBgMain6", "rect", "168 328 380 32" );
	SetChildVar( desktop, "RDCBgMain7", "rect", "548 328 32 32" );
	SetChildVar( desktop, "RDCBgMain8", "rect", "139 43 340 365" );
	SetChildVar( desktop, "RDC", "rect", "138 42 440 320" );
	SetChildVar( desktop, "RDCBtn1", "rect", "150 276 300 32" );
	SetChildVar( desktop, "RDCYesBtnText", "rect", "155 282 240 19" );

	// Hide legacy d3xp-only rows if present.
	static const char *const kLegacyRows[] = { "ADV8", "ADV9", "ADV10" };
	for ( const char *legacyRow : kLegacyRows )
	{
		if ( drawWin_t *dw = desktop->FindChildByName( legacyRow ) )
		{
			SetDrawWinVar( dw, "visible", "0" );
			SetDrawWinVar( dw, "noevents", "1" );
		}
	}

	drawWin_t *rdcDw = desktop->FindChildByName( "RDC" );
	const std::vector<QrayAdvMenuRowDef> rows = BuildQrayAdvancedMenuRows( caps );
	for ( size_t i = 0; i < rows.size(); ++i )
	{
		const QrayAdvMenuRowDef &row = rows[i];
		const int y = 32 + static_cast<int>( i ) * 20;
		if ( row.isExisting )
		{
			SetChildVar( desktop, row.rowName, "rect", va( "20 %d 400 16", y ) );
			SetChildVar( desktop, row.rowName, "visible", "1" );
			SetChildVar( desktop, row.titleName, "rect", "1 1 224 14" );
			SetChildVar( desktop, row.titleName, "text", row.label );
			drawWin_t *primaryDw = desktop->FindChildByName( row.primaryName );
			if ( primaryDw && primaryDw->win )
			{
				SetDrawWinVar( primaryDw, "rect", "240 1 150 14" );
				if ( idChoiceWindow *cw = dynamic_cast<idChoiceWindow *>( primaryDw->win ) )
				{
					cw->RebindChoice( row.cvarName, row.choices.c_str(),
					                  row.values.c_str(), row.choiceType, true, true );
				}
			}
		}
		else if ( rdcDw && rdcDw->win && !desktop->FindChildByName( row.rowName ) )
		{
			const std::string snippet = FormatQrayMenuRowGuiDef( row, y );
			rdcDw->win->AppendParsedWindow( snippet.c_str() );
		}
	}

	// Replace legacy Audio Settings (Speakers, EAX, Reverse Channels, Sound Backend)
	// with live QuakeRay spatial audio controls.
	static const char *const kLegacyAudioRows[] = { "OS6", "SND_EAX", "OS7", "SNDB" };
	for ( const char *legacyAudio : kLegacyAudioRows )
	{
		if ( drawWin_t *dw = desktop->FindChildByName( legacyAudio ) )
		{
			SetDrawWinVar( dw, "visible", "0" );
			SetDrawWinVar( dw, "noevents", "1" );
		}
	}

	SetChildVar( desktop, "OSBox2_1", "rect", "20 221 166 114" );
	SetChildVar( desktop, "OSBox2_3", "rect", "186 221 174 114" );
	SetChildVar( desktop, "OSBox2_4", "rect", "360 221 10 95" );
	SetChildVar( desktop, "OSBox2_5", "rect", "360 309 16 -32" );
	SetChildVar( desktop, "OS9", "rect", "34 314 320 16" );

	drawWin_t *osDw = desktop->FindChildByName( "OptionsSystem" );
	if ( osDw && osDw->win )
	{
		const std::vector<QrayAudioChoiceRowDef> audioRows = BuildQrayAudioMenuChoices();
		for ( size_t i = 0; i < audioRows.size(); ++i )
		{
			const QrayAudioChoiceRowDef &row = audioRows[i];
			if ( !desktop->FindChildByName( row.rowName ) )
			{
				const std::string snippet = FormatQrayAudioChoiceGuiDef( row );
				osDw->win->AppendParsedWindow( snippet.c_str() );
			}
		}
		if ( !desktop->FindChildByName( "QRAY_AUD_REVERB" ) )
		{
			const std::string reverbSnippet = FormatQrayAudioSliderGuiDef(
				"QRAY_AUD_REVERB", "QRAY_AUD_REVERBTitle", "QRAY_AUD_REVERBPrimary",
				"Reverb Gain", "s_qrayReverbGain", 296, 0.0f, 1.0f, 0.05f );
			osDw->win->AppendParsedWindow( reverbSnippet.c_str() );
		}
	}

	desktop->CalcRects( 0, 0 );
	QrayMainMenu_SyncVars( gui );
}

void QrayMainMenu_SyncVars( idUserInterface *gui )
{
	if ( !gui || !R_UseQuakeRay() )
	{
		return;
	}

	const QrayMenuCapabilities caps = QueryCaps();
	NormalizeUpscalerCvar( caps );

	const idCVar *presetVar = cvarSystem ? cvarSystem->Find( "r_qrayQualityPreset" ) : NULL;
	const char *preset = ( presetVar && presetVar->GetString()[0] ) ? presetVar->GetString() : "balanced";
	gui->SetStateInt( "com_machineSpec", QrayQualityPresetToMachineSpec( preset ) );
}

bool QrayMainMenu_HandleVideoCommand( idUserInterface *gui, const char *vcmd )
{
	if ( !gui || !vcmd || !R_UseQuakeRay() || idStr::Icmp( vcmd, "restart" ) == 0 )
	{
		return false;
	}

	if ( idStr::Icmp( vcmd, "recommended" ) == 0 )
	{
		cmdSystem->BufferCommandText( CMD_EXEC_NOW, "qray_config defaults\n" );
		cvarSystem->SetCVarString( "r_qrayQualityPreset", "balanced" );
		if ( !QrayScene_HasLoadedWorld() )
		{
			NormalizeUpscalerCvar( QueryCaps() );
		}
		QrayScene_SyncSettings();
	}
	else if ( const char *preset = MachineSpecVideoCmdToQrayPreset( vcmd ) )
	{
		cvarSystem->SetCVarString( "r_qrayQualityPreset", preset );
		QrayScene_SyncSettings();
	}
	else
	{
		return false;
	}

	QrayMainMenu_SyncVars( gui );
	gui->StateChanged( com_frameTime );

	if ( idUserInterfaceLocal *guiLocal = static_cast<idUserInterfaceLocal *>( gui ) )
	{
		if ( idWindow *desktop = guiLocal->GetDesktop() )
		{
			drawWin_t *os1 = desktop->FindChildByName( "OS1" );
			if ( os1 && os1->win )
			{
				os1->win->ResetTime( 0 );
			}
			const idCVar *mode = cvarSystem ? cvarSystem->Find( "r_mode" ) : NULL;
			const idCVar *fs = cvarSystem ? cvarSystem->Find( "r_fullscreen" ) : NULL;
			if ( ( !mode || !mode->IsModified() ) && ( !fs || !fs->IsModified() ) )
			{
				SetChildVar( desktop, "ResetSystemBtnText", "vidrestrt", "0" );
				SetChildVar( desktop, "OSWarning", "forecolor", "1 1 1 0" );
			}
		}
	}

	return true;
}
