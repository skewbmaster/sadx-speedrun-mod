#include "pch.h"
#include "quick-save-reload.h"

#include <fstream>
#include <filesystem>
#include <string>
#include <intrin.h>
#include "FunctionHook.h"

#define RELOAD_MESSAGE_TIMER_LENGTH 180

enum class QsrMessage
{
	None,
	ReloadPrompt,
	Reloaded
};

bool init = false;
bool force_load = false;
int save_slot_num;

std::string custom_savefile_path;
std::string game_savefile_path;
std::string game_savefile_name;
SaveFileData* savefile_data;

int oldGameMode;
int completedGammaLevels;

bool bad_file = false;
bool bad_path = false;
bool write_failed = false;

bool first_menu_seen = false;
bool has_soft_reset = false;
bool reloaded_this_visit = false;
bool did_initial_skip = false;
bool did_initial_load = false;

QsrMessage active_message = QsrMessage::None;
int message_timer = 0;
int startup_message_timer_length = 0;
int startup_message_timer = 0;

FunctionHook<void, AdvaModeEnum>* CmnAdvaModeProcedureHook = nullptr;

// CmnAdvaModeProcedure handles transitions between main menu screens (title, file select, mode select, etc.).
// We hook it to detect the first exit from the title screen, set up the save state, skip the file selection and go to the main menu
static void HookedCmnAdvaModeProcedure(AdvaModeEnum mode)
{
	void* ret = _ReturnAddress();
	// 0x0050E383 is the title screen Start button call site. Because file select was skipped,
	// we populate the save state and re-enable saving here (when booting up, GB_vmsdisable gets reset to 1).
	if (init && !did_initial_load && ret == (void*)0x0050E383)
	{
		did_initial_load = true;
		reload_save_file(false);
		GB_vmsdisable = 0;
	}

	CmnAdvaModeProcedureHook->Original(mode);
}

static void show_message(QsrMessage message)
{
	active_message = message;
	message_timer = 0;
}

static void apply_initial_file_select_skip()
{
	if (did_initial_skip || TitleNewTp == nullptr || TitleNewTp->awp == nullptr)
		return;

	// Redirect the first Start press from the title screen straight to the main menu.
	did_initial_skip = true;
	TitleNewWk* twk = (TitleNewWk*)TitleNewTp->awp;
	twk->NextMode = ADVA_MODE_TITLE_MENU;
}

static void handle_menu_entry()
{
	// GameModes_Menu is entered once on boot, every subsequent entry is a soft reset.
	if (!first_menu_seen)
	{
		first_menu_seen = true;
		return;
	}

	has_soft_reset = true;
	reloaded_this_visit = false;
	startup_message_timer = startup_message_timer_length;

	if (force_load)
		reload_save_file(true);
	else
		show_message(QsrMessage::ReloadPrompt);
}

static void handle_menu_input()
{
	int menuState = -1;
	if (SeqTP != nullptr && SeqTP->awp != nullptr)
		menuState = SeqTP->awp->work.ub[4];

	// Only active on the title screen (5) and main menu (6).
	bool on_title_or_main_menu = (menuState == 5 || menuState == 6);
	if (!on_title_or_main_menu)
	{
		active_message = QsrMessage::None;
		return;
	}

	if (has_soft_reset && !force_load && !reloaded_this_visit && (ControllerPointers[0]->PressedButtons & Buttons_Y))
		reload_save_file(true);
}

static bool draw_startup_message()
{
	if (startup_message_timer >= startup_message_timer_length)
		return false;

	if (!init)
	{
		SetDebugFontColor(0xFFFF0000);
		DisplayDebugString(NJM_LOCATION(1, 1), "SADX Quick Save Reload - WARNING:");

		if (bad_file)
			DisplayDebugString(NJM_LOCATION(1, 2), "Bad save file provided, The mod will not operate");
		else if (bad_path)
			DisplayDebugString(NJM_LOCATION(1, 2), "Provided save file doesn't exist, The mod will not operate");
		else if (write_failed)
			DisplayDebugString(NJM_LOCATION(1, 2), "Could not write the game savedata, The mod will not operate");
		else
			DisplayDebugString(NJM_LOCATION(1, 2), "Save file could not be opened, The mod will not operate");

		if (startup_message_timer > (startup_message_timer_length / 2))
		{
			int remaining_time = (startup_message_timer_length - startup_message_timer) / 60 + 1;
			SetDebugFontColor(0xFF00FFAA);
			DisplayDebugStringFormatted(NJM_LOCATION(1, 4), "(This message will disappear in %d seconds)", remaining_time);
		}
	}
	else
	{
		SetDebugFontColor(0xFF00FF00);
		DisplayDebugString(NJM_LOCATION(1, 1), "SADX Quick Save Reload");
		DisplayDebugStringFormatted(NJM_LOCATION(1, 2), "Using [%s]", custom_savefile_path.c_str());

		if (startup_message_timer > (startup_message_timer_length / 2))
		{
			int remaining_time = (startup_message_timer_length - startup_message_timer) / 60 + 1;
			SetDebugFontColor(0xFF00FFAA);
			DisplayDebugStringFormatted(NJM_LOCATION(1, 4), "(This message will disappear in %d seconds)", remaining_time);
		}
	}

	if (ControllerPointers[0]->PressedButtons & Buttons_Y)
		startup_message_timer = startup_message_timer_length;
	else
		startup_message_timer++;

	return true;
}

static void draw_reload_message()
{
	if (active_message == QsrMessage::None)
		return;

	SetDebugFontColor(0xFF00FFAA);
	DisplayDebugString(NJM_LOCATION(1, 1), "SADX Quick Save Reload");
	if (active_message == QsrMessage::Reloaded)
		DisplayDebugString(NJM_LOCATION(1, 2), "Reloaded save file");
	else
		DisplayDebugString(NJM_LOCATION(1, 2), "Press Y to reload file");

	message_timer++;
	if (message_timer >= RELOAD_MESSAGE_TIMER_LENGTH)
		active_message = QsrMessage::None;
}

void init_quick_save_reload(std::string savepath, std::string filepath, int savenum, bool forceload, int startupmessagetimerlength)
{
	custom_savefile_path = filepath;
	game_savefile_path = savepath;
	save_slot_num = savenum;
	force_load = forceload;
	startup_message_timer_length = startupmessagetimerlength * 60;

	if (filepath.empty())
		return;

	if (save_slot_num < 10)
		game_savefile_name = std::string("SonicDX0" + std::to_string(save_slot_num) + ".snc");
	else
		game_savefile_name = std::string("SonicDX" + std::to_string(save_slot_num) + ".snc");

	if (!load_save_file_data())
		return;

	if (!write_to_dest_save_file())
		return;

	init = true;
	CmnAdvaModeProcedureHook = new FunctionHook<void, AdvaModeEnum>(CmnAdvaModeProcedure, HookedCmnAdvaModeProcedure);
}

void onFrame_quick_save_reload()
{
	if (init && GameMode == GameModes_Menu)
	{
		apply_initial_file_select_skip();

		if (oldGameMode != GameModes_Menu)
			handle_menu_entry();

		handle_menu_input();
	}

	oldGameMode = GameMode;

	ScaleDebugFontQSR(15, true);
	if (draw_startup_message())
		return;

	draw_reload_message();
}

void reload_save_file(bool show_msg)
{
	if ((SaveFile.Emblems[0xB] & 0x8 && !(SaveFile.Emblems[0xB] & 0x2) && completedGammaLevels == 0) // If done with gamma hot shelter but not red mountain, and not incremented
		|| (SaveFile.Emblems[0xB] & 0x2 && completedGammaLevels == 1) // If done with red mountain and only incremented levels once
		|| (SaveFile.Emblems[0xB] & 0x1 && completedGammaLevels == 2)) // If done with windy valley and only incremented levels twice
	{
		if (force_load && oldGameMode != GameMode)
		{
			completedGammaLevels++;
			return;
		}
	}

	completedGammaLevels = 0;

	if (show_msg)
	{
		reloaded_this_visit = true;
		show_message(QsrMessage::Reloaded);
	}

	write_to_dest_save_file(); // Write initial save data into file immediately

	// This list gets cleared after you choose a file, we should do the same
	GCMemoca_State.u8FileName = save_slot_num;
	if (GCMemoca_State.string == nullptr)
	{
		GCMemoca_State.string = (char*) malloc(14); // SonicDX00.snc
		if (GCMemoca_State.string == nullptr)
			return;
	}
	strcpy_s(GCMemoca_State.string, 14, game_savefile_name.c_str());

	memcpy_s(&SaveFile, sizeof(SaveFileData), savefile_data, sizeof(SaveFileData)); // Load save data into what the game will use for save loading
	LoadSave();
}

bool load_save_file_data()
{
	savefile_data = (SaveFileData*) malloc(sizeof(SaveFileData));
	if (savefile_data == nullptr) // Allocate memory for custom file data
		return false;

	if (!std::filesystem::exists(custom_savefile_path)) // Check if custom file exists
	{
		bad_path = true;
		return false;
	}

	int file_size = std::filesystem::file_size(custom_savefile_path);
	if (file_size != sizeof(SaveFileData)) // Check if file size is correct
	{
		bad_file = true;
		return false;
	}
	std::ifstream file(custom_savefile_path, std::ios::in | std::ios::binary);
	if (!file.is_open())
		return false;
	file.read((char*)savefile_data, sizeof(SaveFileData)); // Open and read custom file, save data to persistent memory
	file.close();

	return true;
}

bool write_to_dest_save_file()
{
	std::ofstream save_file(game_savefile_path + game_savefile_name, std::ios::out | std::ios::binary);
	if (!save_file.is_open()) // Create/overwrite the SonicDX.snc file at the desired slot
	{
		write_failed = true;
		return false;
	}
	save_file.write((char*)savefile_data, sizeof(SaveFileData));
	save_file.close();

	return true;
}

void ScaleDebugFontQSR(int scale, bool enableFontScaling) // thanks to PkR for this code https://github.com/PiKeyAr/sadx-debug-mode/
{
	float FontScale;
	if (!enableFontScaling) FontScale = 1.0f;
	else
	{
		if ((float)HorizontalResolution / (float)VerticalResolution > 1.33f) FontScale = floor((float)VerticalResolution / 480.0f);
		else FontScale = floor((float)HorizontalResolution / 640.0f);
	}
	SetDebugFontSize(FontScale * scale);
}