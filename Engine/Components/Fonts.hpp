/**
 *  Fonts.hpp
 *  ONScripter-RU
 *
 *  Low level font control code based on freetype.
 *
 *  Consult LICENSE file for licensing terms and copyright holders.
 */

#pragma once

#include "External/Compatibility.hpp"
#include "Engine/Components/Base.hpp"

#include "Support/SDLCompat.hpp"
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_OUTLINE_H
#include FT_GLYPH_H
#include FT_STROKER_H
#include FT_SYNTHESIS_H
#include FT_TRUETYPE_IDS_H

#include <memory>
#include <unordered_map>

struct GlyphParams;
class BaseReader;
class GlyphValues;

class Font {
private:
	// These functions update the "face" variable to the internal ttf bold/italic/bolditalic face if that exists, otherwise to an alias.
	// They should be called before each render.
	void setBold() {
		face = hasInternalBoldFace ? bold_face : bold_alias ? bold_alias : normal_face;
	}
	void setItalic() {
		face = hasInternalItalicFace ? italic_face : italic_alias ? italic_alias : normal_face;
	}
	void setBoldItalic() {
		if (hasInternalBoldItalicFace) {
			face = bold_italic_face;
		} else if (bold_italic_alias) {
			face = bold_italic_alias;
		} else if (hasInternalBoldFace) {
			face = bold_face;
		} else if (bold_alias) {
			face = bold_alias;
		} else if (hasInternalItalicFace) {
			face = italic_face;
		} else if (italic_alias) {
			face = italic_alias;
		} else {
			face = normal_face;
		}
	}
	void setReset() {
		face = normal_face;
	}
	void drawBorder(FT_Glyph *glyph, int border);
	int border_width{0};
	int current_size{0};
	FT_Face prev_face{nullptr};

public:
	FT_Face face{nullptr}; //current_face
	FT_Face normal_face{nullptr};
	FT_Face bold_face{nullptr};
	FT_Face italic_face{nullptr};
	FT_Face bold_italic_face{nullptr};

	std::unique_ptr<char[]> path;
	bool loaded{false};

	bool hasInternalBoldFace{false};
	bool hasInternalItalicFace{false};
	bool hasInternalBoldItalicFace{false};
	FT_Face bold_alias{nullptr};
	FT_Face italic_alias{nullptr};
	FT_Face bold_italic_alias{nullptr};

	FT_Error err{0};

	// Right-to-left font slots (see FontsController): flipGlyphs mirrors every rendered glyph horizontally,
	// rtlFallback marks glyphs that stand in for ones the game font lacks (no kerning across faces).
	bool flipGlyphs{false};
	bool rtlFallback{false};
	float sizeScale{1.0f}; // optional per-font size correction (right-to-left font sets)
	float lineScale{1.0f}; // right-to-left font sets keep the line height of the font they replace
	bool allowSyntheticBold{false}; // right-to-left fonts have no bold faces: bold text is emboldened instead
	bool syntheticBold{false};      // set by setStyle

	SDL_Surface *freetypeToSDLSurface(FT_Bitmap *ft_bmp, SDL_Color fg, SDL_Color bg);
	GlyphValues *renderGlyph(GlyphParams *key, SDL_Color fg, SDL_Color bg);
	GlyphValues *measureGlyph(GlyphParams *key);

	FT_GlyphSlot loadGlyph(uint32_t unicode, unsigned int &charIndex) {
		charIndex = FT_Get_Char_Index(face, unicode);
		err       = FT_Load_Glyph(face, charIndex,
                            FT_LOAD_NO_BITMAP | FT_LOAD_NO_HINTING); // constant for now
		if (!err && syntheticBold && face->glyph->format == FT_GLYPH_FORMAT_OUTLINE)
			FT_GlyphSlot_Embolden(face->glyph);
		//sendToLog(LogLevel::Error, "FT_Load_Glyph error = 0x%X\n",err);
		return face->glyph;
	}

	void setSize(int val, unsigned int id, int preset_id);
	void setBorder(int val) {
		border_width = val;
	} // in 1/64ths
	void setStyle(bool bold, bool italic) {
		if (allowSyntheticBold) {
			// right-to-left fonts: the game's bold/italic aliases point at fonts without Arabic, so bold is emboldened
			face          = normal_face;
			syntheticBold = bold;
			return;
		}
		syntheticBold = false;
		if (bold && italic)
			setBoldItalic();
		else if (bold)
			setBold();
		else if (italic)
			setItalic();
		else
			setReset();
	}

	int ascent();
	int lineskip();
	float kerning(unsigned int left, unsigned int right); // expects FT indices, NOT codepoints
};

class FontsController : public BaseController {
	BaseReader **reader{nullptr};

public:
	FT_Library freetype{}; //normally private
	size_t fonts_number{0};
	size_t user_fonts_number{0};

	// Slots 0-9 are the game's own fonts, loaded from <game>/fonts. Slot 10 is
	// not game data: it holds a monospace face taken from the host system for the
	// performance counter, which wants fixed advances so the columns stop moving
	// as the digits change. It stays empty on hosts we have no verified path for,
	// and the counter falls back to font 0; see loadMonospaceFont. It is deliberately outside fonts_number, so nothing
	// that walks the game fonts -- isFontLoaded, the override tables -- can reach
	// it, and a script asking for font 10 still gets the "missing font" path.
	static constexpr unsigned int MonospaceSlot{10};
	// Right-to-left fonts (--rtl-font-dir, the Arabic translation's default.ttf and font1-9). Their glyphs are
	// drawn mirrored, because that translation's Windows build flips {a:r:} text as a whole. Each file is loaded
	// twice: RtlFlipBase+i renders flipped for {a:r:} text, RtlPlainBase+i renders as stored and only stands in
	// for characters the game font i lacks (Arabic menu labels the translation stores pre-reversed).
	static constexpr unsigned int RtlSlots{10};
	static constexpr unsigned int RtlFlipBase{MonospaceSlot + 1};
	static constexpr unsigned int RtlPlainBase{RtlFlipBase + RtlSlots};
	// Optional alternative fonts for {a:r:} text, picked in the game's settings (rtlfontset command). They are
	// ordinary (unmirrored) fonts listed in <lang-dir>/fonts_sets/sets.cfg ("folder scale" per line); each set may
	// replace any of the slots and keeps its own slot numbers, so switching never needs a glyph cache reset.
	static constexpr unsigned int RtlMaxSets{8};
	static constexpr unsigned int RtlSetBase{RtlPlainBase + RtlSlots};
	Font fonts[RtlSetBase + RtlMaxSets * RtlSlots]{};
	unsigned int rtlSetCount{0};
	int rtlActiveSet{-1}; // -1: the translation's own fonts
	// Sets load on first use (ensureRtlSet). A set's own fontN files fill its slots; the slots it has no file for
	// get its main font (font1) sized to the width of the translation's font in that slot, so menus keep their layout.
	char rtlSetDirs[RtlMaxSets][PATH_MAX]{};
	float rtlSetScales[RtlMaxSets]{};
	bool rtlSetLoaded[RtlMaxSets]{};
	void ensureRtlSet(unsigned int set);
	int rtlTextScale{100}; // percent applied to {a:r:} text only (rtlfontsize)
	// reading options for {a:r:} text (rtltextstyle)
	bool rtlHideMarks{false}; // vowel marks (tashkeel) are not drawn
	bool rtlJustify{false};   // lines that wrap are stretched to the full width, like a printed book
	bool rtlBold{false};      // drawn bold
	unsigned int fontForCodepoint(unsigned int id, bool rtlText, uint32_t codepoint);
	void loadRtlFontSets();
	Font user_fonts[10]{};
	bool monospaceLoaded{false};
	bool glyphStorageOptimisation{false};

	std::unordered_map<unsigned int, unsigned int> baseFontOverrides;
	std::unordered_map<unsigned int, std::unordered_map<unsigned int, unsigned int>> presetFontOverrides;
	std::unordered_map<unsigned int, float> baseSizeMultipliers;
	std::unordered_map<unsigned int, std::unordered_map<unsigned int, float>> presetSizeMultipliers;

	bool loadFont(Font &f, size_t i, bool user);
	bool loadFontFromDir(Font &f, size_t i, const char *dir);
	bool loadMonospaceFont();
	void initFontOverrides(const std::string &o);
	void initFontMultiplier(const std::string &m);
	Font &getFont(unsigned int id, int preset_id = -1);
	float getMultiplier(unsigned int id, int preset_id);
	void passReader(BaseReader **br) {
		reader = br;
	}
	void passRoot(const char *root) {
		copystr(fontdir, root, sizeof(fontdir));
	}
	void passRtlRoot(const char *root) {
		copystr(rtlfontdir, root, sizeof(rtlfontdir));
	}
	void passRtlSetsRoot(const char *root) {
		copystr(rtlsetsdir, root, sizeof(rtlsetsdir));
	}
	int ownInit() override;
	int ownDeinit() override;
	char fontdir[PATH_MAX]{};
	char userfontdir[PATH_MAX]{};
	char rtlfontdir[PATH_MAX]{};
	char rtlsetsdir[PATH_MAX]{};
	FontsController()
	    : BaseController(this) {}
};

extern FontsController fonts;
