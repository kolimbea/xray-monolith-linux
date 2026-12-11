#pragma once

class CUIXml;

class CMMSound
{
public:
	CMMSound();
	~CMMSound();
	void Init(CUIXml& xml_doc, LPCSTR path);
	void whell_Play();
	void whell_Stop();
	void whell_Click();
	void whell_UpdateMoving(float frequency);

	void music_Play();
	void music_Stop();
	void music_Update();

	void all_Stop();

	// Stops the main menu's music wherever its window is: the start menu's window can outlive the
	// menu (it is a Lua object, freed by the garbage collector), and its theme then went on playing
	// over the level that was loaded from it.
	static void StopMenuMusic();
protected:
	static CMMSound* s_playing;

	IC bool check_file(LPCSTR fname);

	ref_sound m_music_stereo;

	ref_sound m_whell;
	ref_sound m_whell_click;
	bool m_bRandom;
	xr_vector<xr_string> m_play_list;
	CRandom m_random;
};
