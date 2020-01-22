/* Copyright (c) 2013-2018 Jeffrey Pfau
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */
#include <mgba-util/gui/font.h>
#include <mgba-util/gui/font-metrics.h>
#include <mgba-util/image/png-io.h>
#include <mgba-util/string.h>
#include <mgba-util/vfs.h>

#include <GLES3/gl3.h>

#include <switch.h>

#include <ft2build.h>
#include FT_FREETYPE_H

#define GLYPH_HEIGHT 24
#define CELL_HEIGHT 32
#define CELL_WIDTH 32
#define MAX_GLYPHS 1024

#define CJK_FONT_SIZE 24
#define CJK_ATLAS_SIZE 512
#define CJK_MAX_CACHE 2048
#define CJK_HASH_BUCKETS 512

enum CjkGlyphState {
	CJK_GLYPH_BLANK,
	CJK_GLYPH_METRICS,
	CJK_GLYPH_READY,
	CJK_GLYPH_FAILED,
};

struct CjkGlyphEntry {
	uint32_t codepoint;
	int atlasX, atlasY;
	int width, height;
	int advanceX;
	int bearingX, bearingY;
	enum CjkGlyphState state;
	struct CjkGlyphEntry* next;
	struct CjkGlyphEntry* prevLRU;
	struct CjkGlyphEntry* nextLRU;
};

static const GLfloat _offsets[] = {
	0.f, 0.f,
	1.f, 0.f,
	1.f, 1.f,
	0.f, 1.f,
};

static const GLchar* const _gles3Header =
	"#version 300 es\n"
	"precision mediump float;\n";

static const char* const _vertexShader =
	"in vec2 offset;\n"
	"in vec3 origin;\n"
	"in vec2 glyph;\n"
	"in vec2 dims;\n"
	"in mat2 transform;\n"
	"in vec4 color;\n"
	"out vec4 fragColor;\n"
	"out vec2 texCoord;\n"

	"void main() {\n"
	"	texCoord = (glyph + offset * dims) / 512.0;\n"
	"	vec2 scaledOffset = (transform * (offset * 2.0 - vec2(1.0)) + vec2(1.0)) / 2.0 * dims;\n"
	"	fragColor = color;\n"
	"	gl_Position = vec4((origin.x + scaledOffset.x) / 640.0 - 1.0, -(origin.y + scaledOffset.y) / 360.0 + 1.0, origin.z, 1.0);\n"
	"}";

static const char* const _fragmentShader =
	"in vec2 texCoord;\n"
	"in vec4 fragColor;\n"
	"out vec4 outColor;\n"
	"uniform sampler2D tex;\n"
	"uniform float cutoff;\n"
	"uniform vec3 colorModulus;\n"

	"void main() {\n"
	"	vec4 texColor = texture2D(tex, texCoord);\n"
	"	texColor.a = clamp((texColor.a - cutoff) / (1.0 - cutoff), 0.0, 1.0);\n"
	"	texColor.rgb = fragColor.rgb * colorModulus;\n"
	"	texColor.a *= fragColor.a;\n"
	"	outColor = texColor;\n"
	"}";

struct GUIFont {
	GLuint font;
	int currentGlyph;
	GLuint program;
	GLuint vbo;
	GLuint vao;
	GLuint texLocation;
	GLuint cutoffLocation;
	GLuint colorModulusLocation;

	GLuint originLocation;
	GLuint glyphLocation;
	GLuint dimsLocation;
	GLuint transformLocation[2];
	GLuint colorLocation;

	GLuint originVbo;
	GLuint glyphVbo;
	GLuint dimsVbo;
	GLuint transformVbo[2];
	GLuint colorVbo;

	GLfloat originData[MAX_GLYPHS][3];
	GLfloat glyphData[MAX_GLYPHS][2];
	GLfloat dimsData[MAX_GLYPHS][2];
	GLfloat transformData[2][MAX_GLYPHS][2];
	GLfloat colorData[MAX_GLYPHS][4];

	/* CJK font rendering */
	FT_Library ftLibrary;
	FT_Face cjkFace;
	GLuint cjkTexture;
	int cjkAtlasX;
	int cjkAtlasY;
	int cjkAtlasRowH;
	struct CjkGlyphEntry* cjkBuckets[CJK_HASH_BUCKETS];
	struct CjkGlyphEntry* cjkLRUHead;
	struct CjkGlyphEntry* cjkLRUTail;
	int cjkGlyphCount;

	int glyphTex[MAX_GLYPHS];
};

static struct CjkGlyphEntry* _cjkGetEntry(struct GUIFont* font, uint32_t codepoint, bool render);
static int _cjkMeasureWidth(struct GUIFont* font, uint32_t codepoint);
static void _cjkFlushPending(struct GUIFont* font);

static bool _loadTexture(const char* path) {
	struct VFile* vf = VFileOpen(path, O_RDONLY);
	if (!vf) {
		return false;
	}
	png_structp png = PNGReadOpen(vf, 0);
	png_infop info = png_create_info_struct(png);
	png_infop end = png_create_info_struct(png);
	bool success = false;
	if (png && info && end) {
		success = PNGReadHeader(png, info);
	}
	void* pixels = NULL;
	if (success) {
		unsigned height = png_get_image_height(png, info);
		unsigned width = png_get_image_width(png, info);
		pixels = malloc(width * height);
		if (pixels) {
			success = PNGReadPixels8(png, info, pixels, width, height, width);
			success = success && PNGReadFooter(png, end);
		} else {
			success = false;
		}
		if (success) {
			glTexImage2D(GL_TEXTURE_2D, 0, GL_ALPHA, width, height, 0, GL_ALPHA, GL_UNSIGNED_BYTE, pixels);
		}
	}
	PNGReadClose(png, info, end);
	if (pixels) {
		free(pixels);
	}
	vf->close(vf);
	return success;
}

struct GUIFont* GUIFontCreate(void) {
	struct GUIFont* font = malloc(sizeof(struct GUIFont));
	if (!font) {
		return NULL;
	}
	glGenTextures(1, &font->font);
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, font->font);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	if (!_loadTexture("romfs:/font-new.png")) {
		GUIFontDestroy(font);
		return NULL;
	}

	font->currentGlyph = 0;
	font->program = glCreateProgram();
	GLuint vertexShader = glCreateShader(GL_VERTEX_SHADER);
	GLuint fragmentShader = glCreateShader(GL_FRAGMENT_SHADER);
	const GLchar* shaderBuffer[2];

	shaderBuffer[0] = _gles3Header;

	shaderBuffer[1] = _vertexShader;
	glShaderSource(vertexShader, 2, shaderBuffer, NULL);

	shaderBuffer[1] = _fragmentShader;
	glShaderSource(fragmentShader, 2, shaderBuffer, NULL);

	glAttachShader(font->program, vertexShader);
	glAttachShader(font->program, fragmentShader);

	glCompileShader(fragmentShader);

	GLint success;
	glGetShaderiv(fragmentShader, GL_COMPILE_STATUS, &success);
	if (!success) {
		GLchar msg[512];
		glGetShaderInfoLog(fragmentShader, sizeof(msg), NULL, msg);
		puts(msg);
	}

	glCompileShader(vertexShader);

	glGetShaderiv(vertexShader, GL_COMPILE_STATUS, &success);
	if (!success) {
		GLchar msg[512];
		glGetShaderInfoLog(vertexShader, sizeof(msg), NULL, msg);
		puts(msg);
	}

	glLinkProgram(font->program);

	glGetProgramiv(font->program, GL_LINK_STATUS, &success);
	if (!success) {
		GLchar msg[512];
		glGetProgramInfoLog(font->program, sizeof(msg), NULL, msg);
		puts(msg);
	}

	glDeleteShader(vertexShader);
	glDeleteShader(fragmentShader);

	font->texLocation = glGetUniformLocation(font->program, "tex");
	font->cutoffLocation = glGetUniformLocation(font->program, "cutoff");
	font->colorModulusLocation = glGetUniformLocation(font->program, "colorModulus");

	font->originLocation = glGetAttribLocation(font->program, "origin");
	font->glyphLocation = glGetAttribLocation(font->program, "glyph");
	font->dimsLocation = glGetAttribLocation(font->program, "dims");
	font->transformLocation[0] = glGetAttribLocation(font->program, "transform");
	font->transformLocation[1] = font->transformLocation[0] + 1;
	font->colorLocation = glGetAttribLocation(font->program, "color");

	GLuint offsetLocation = glGetAttribLocation(font->program, "offset");

	glGenVertexArrays(1, &font->vao);
	glBindVertexArray(font->vao);

	glGenBuffers(1, &font->vbo);
	glBindBuffer(GL_ARRAY_BUFFER, font->vbo);
	glBufferData(GL_ARRAY_BUFFER, sizeof(_offsets), _offsets, GL_STATIC_DRAW);
	glVertexAttribPointer(offsetLocation, 2, GL_FLOAT, GL_FALSE, 0, NULL);
	glVertexAttribDivisor(offsetLocation, 0);
	glEnableVertexAttribArray(offsetLocation);

	glGenBuffers(1, &font->originVbo);
	glBindBuffer(GL_ARRAY_BUFFER, font->originVbo);
	glBufferData(GL_ARRAY_BUFFER, sizeof(GLfloat) * 3 * MAX_GLYPHS, NULL, GL_STREAM_DRAW);
	glVertexAttribPointer(font->originLocation, 3, GL_FLOAT, GL_FALSE, 0, NULL);
	glVertexAttribDivisor(font->originLocation, 1);
	glEnableVertexAttribArray(font->originLocation);

	glGenBuffers(1, &font->glyphVbo);
	glBindBuffer(GL_ARRAY_BUFFER, font->glyphVbo);
	glBufferData(GL_ARRAY_BUFFER, sizeof(GLfloat) * 2 * MAX_GLYPHS, NULL, GL_STREAM_DRAW);
	glVertexAttribPointer(font->glyphLocation, 2, GL_FLOAT, GL_FALSE, 0, NULL);
	glVertexAttribDivisor(font->glyphLocation, 1);
	glEnableVertexAttribArray(font->glyphLocation);

	glGenBuffers(1, &font->dimsVbo);
	glBindBuffer(GL_ARRAY_BUFFER, font->dimsVbo);
	glBufferData(GL_ARRAY_BUFFER, sizeof(GLfloat) * 2 * MAX_GLYPHS, NULL, GL_STREAM_DRAW);
	glVertexAttribPointer(font->dimsLocation, 2, GL_FLOAT, GL_FALSE, 0, NULL);
	glVertexAttribDivisor(font->dimsLocation, 1);
	glEnableVertexAttribArray(font->dimsLocation);

	glGenBuffers(2, font->transformVbo);
	glBindBuffer(GL_ARRAY_BUFFER, font->transformVbo[0]);
	glBufferData(GL_ARRAY_BUFFER, sizeof(GLfloat) * 2 * MAX_GLYPHS, NULL, GL_STREAM_DRAW);
	glVertexAttribPointer(font->transformLocation[0], 2, GL_FLOAT, GL_FALSE, 0, NULL);
	glVertexAttribDivisor(font->transformLocation[0], 1);
	glEnableVertexAttribArray(font->transformLocation[0]);
	glBindBuffer(GL_ARRAY_BUFFER, font->transformVbo[1]);
	glBufferData(GL_ARRAY_BUFFER, sizeof(GLfloat) * 2 * MAX_GLYPHS, NULL, GL_STREAM_DRAW);
	glVertexAttribPointer(font->transformLocation[1], 2, GL_FLOAT, GL_FALSE, 0, NULL);
	glVertexAttribDivisor(font->transformLocation[1], 1);
	glEnableVertexAttribArray(font->transformLocation[1]);

	glGenBuffers(1, &font->colorVbo);
	glBindBuffer(GL_ARRAY_BUFFER, font->colorVbo);
	glBufferData(GL_ARRAY_BUFFER, sizeof(GLfloat) * 4 * MAX_GLYPHS, NULL, GL_STREAM_DRAW);
	glVertexAttribPointer(font->colorLocation, 4, GL_FLOAT, GL_FALSE, 0, NULL);
	glVertexAttribDivisor(font->colorLocation, 1);
	glEnableVertexAttribArray(font->colorLocation);

	glBindVertexArray(0);

	/* Initialize CJK font rendering */
	font->ftLibrary = NULL;
	font->cjkFace = NULL;
	font->cjkTexture = 0;
	font->cjkAtlasX = 0;
	font->cjkAtlasY = 0;
	font->cjkAtlasRowH = 0;
	font->cjkGlyphCount = 0;
	font->cjkLRUHead = NULL;
	font->cjkLRUTail = NULL;
	memset(font->cjkBuckets, 0, sizeof(font->cjkBuckets));

	if (!FT_Init_FreeType(&font->ftLibrary)) {
		PlFontData fd;
		if (R_SUCCEEDED(plGetSharedFontByType(&fd, PlSharedFontType_ChineseSimplified))) {
			if (!FT_New_Memory_Face(font->ftLibrary, (const FT_Byte*) fd.address, fd.size, 0, &font->cjkFace)) {
				FT_Set_Pixel_Sizes(font->cjkFace, 0, CJK_FONT_SIZE);

				glGenTextures(1, &font->cjkTexture);
				glActiveTexture(GL_TEXTURE1);
				glBindTexture(GL_TEXTURE_2D, font->cjkTexture);
				glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
				glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
				glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
				glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);

				glTexImage2D(GL_TEXTURE_2D, 0, GL_ALPHA, CJK_ATLAS_SIZE, CJK_ATLAS_SIZE, 0, GL_ALPHA, GL_UNSIGNED_BYTE, NULL);
				glActiveTexture(GL_TEXTURE0);
			}
		}
	}

	return font;
}

void GUIFontDestroy(struct GUIFont* font) {
	glDeleteBuffers(1, &font->vbo);
	glDeleteBuffers(1, &font->originVbo);
	glDeleteBuffers(1, &font->glyphVbo);
	glDeleteBuffers(1, &font->dimsVbo);
	glDeleteBuffers(2, font->transformVbo);
	glDeleteBuffers(1, &font->colorVbo);
	glDeleteProgram(font->program);
	glDeleteTextures(1, &font->font);
	glDeleteVertexArrays(1, &font->vao);

	/* Clean up CJK resources */
	if (font->cjkTexture) {
		glDeleteTextures(1, &font->cjkTexture);
	}
	if (font->cjkFace) {
		FT_Done_Face(font->cjkFace);
	}
	if (font->ftLibrary) {
		FT_Done_FreeType(font->ftLibrary);
	}

	/* Free CJK glyph cache entries */
	for (int i = 0; i < CJK_HASH_BUCKETS; ++i) {
		struct CjkGlyphEntry* entry = font->cjkBuckets[i];
		while (entry) {
			struct CjkGlyphEntry* next = entry->next;
			free(entry);
			entry = next;
		}
	}

	free(font);
}

unsigned GUIFontHeight(const struct GUIFont* font) {
	UNUSED(font);
	return GLYPH_HEIGHT;
}

unsigned GUIFontGlyphWidth(const struct GUIFont* font, uint32_t glyph) {
	if (glyph > 0x7F) {
		int advance = _cjkMeasureWidth((struct GUIFont*) font, glyph);
		if (advance >= 0) {
			return advance;
		}
		glyph = '?';
	}
	return defaultFontMetrics[glyph].width * 2;
}

void GUIFontIconMetrics(const struct GUIFont* font, enum GUIIcon icon, unsigned* w, unsigned* h) {
	UNUSED(font);
	if (icon >= GUI_ICON_MAX) {
		if (w) {
			*w = 0;
		}
		if (h) {
			*h = 0;
		}
	} else {
		if (w) {
			*w = defaultIconMetrics[icon].width * 2;
		}
		if (h) {
			*h = defaultIconMetrics[icon].height * 2;
		}
	}
}

static int _cjkBucketIndex(uint32_t codepoint) {
	return (int) (codepoint % CJK_HASH_BUCKETS);
}

static struct CjkGlyphEntry* _cjkLookup(struct GUIFont* font, uint32_t codepoint) {
	struct CjkGlyphEntry* entry = font->cjkBuckets[_cjkBucketIndex(codepoint)];
	while (entry) {
		if (entry->codepoint == codepoint) {
			return entry;
		}
		entry = entry->next;
	}
	return NULL;
}

static void _cjkLRUUnlink(struct GUIFont* font, struct CjkGlyphEntry* entry) {
	if (entry->prevLRU) {
		entry->prevLRU->nextLRU = entry->nextLRU;
	} else {
		font->cjkLRUHead = entry->nextLRU;
	}
	if (entry->nextLRU) {
		entry->nextLRU->prevLRU = entry->prevLRU;
	} else {
		font->cjkLRUTail = entry->prevLRU;
	}
	entry->prevLRU = NULL;
	entry->nextLRU = NULL;
}

static void _cjkLRUTouch(struct GUIFont* font, struct CjkGlyphEntry* entry) {
	if (font->cjkLRUHead == entry) {
		return;
	}
	_cjkLRUUnlink(font, entry);
	entry->nextLRU = font->cjkLRUHead;
	if (font->cjkLRUHead) {
		font->cjkLRUHead->prevLRU = entry;
	}
	font->cjkLRUHead = entry;
	if (!font->cjkLRUTail) {
		font->cjkLRUTail = entry;
	}
}

static void _cjkEntryFree(struct GUIFont* font, struct CjkGlyphEntry* entry) {
	struct CjkGlyphEntry** link = &font->cjkBuckets[_cjkBucketIndex(entry->codepoint)];
	while (*link) {
		if (*link == entry) {
			*link = entry->next;
			break;
		}
		link = &(*link)->next;
	}
	_cjkLRUUnlink(font, entry);
	--font->cjkGlyphCount;
	free(entry);
}

static void _cjkEvictOldest(struct GUIFont* font, const struct CjkGlyphEntry* exclude) {
	struct CjkGlyphEntry* victim = font->cjkLRUTail;
	while (victim && victim == exclude) {
		victim = victim->prevLRU;
	}
	if (victim) {
		_cjkEntryFree(font, victim);
	}
}

static struct CjkGlyphEntry* _cjkAlloc(struct GUIFont* font, uint32_t codepoint) {
	struct CjkGlyphEntry* entry = calloc(1, sizeof(struct CjkGlyphEntry));
	if (!entry) {
		return NULL;
	}
	entry->codepoint = codepoint;
	entry->state = CJK_GLYPH_METRICS;

	int bucket = _cjkBucketIndex(codepoint);
	entry->next = font->cjkBuckets[bucket];
	font->cjkBuckets[bucket] = entry;
	++font->cjkGlyphCount;

	entry->nextLRU = font->cjkLRUHead;
	if (font->cjkLRUHead) {
		font->cjkLRUHead->prevLRU = entry;
	}
	font->cjkLRUHead = entry;
	if (!font->cjkLRUTail) {
		font->cjkLRUTail = entry;
	}

	if (font->cjkGlyphCount > CJK_MAX_CACHE) {
		_cjkEvictOldest(font, entry);
	}
	return entry;
}

static bool _cjkLoadGlyph(struct GUIFont* font, uint32_t codepoint) {
	FT_UInt glyphIndex = FT_Get_Char_Index(font->cjkFace, codepoint);
	if (!glyphIndex && codepoint != 0) {
		return false;
	}
	return !FT_Load_Glyph(font->cjkFace, glyphIndex, FT_LOAD_DEFAULT);
}

static bool _cjkLoadMetrics(struct GUIFont* font, struct CjkGlyphEntry* entry, uint32_t codepoint) {
	if (!_cjkLoadGlyph(font, codepoint)) {
		return false;
	}
	FT_GlyphSlot slot = font->cjkFace->glyph;
	entry->advanceX = slot->advance.x >> 6;
	entry->bearingX = slot->metrics.horiBearingX >> 6;
	entry->bearingY = slot->metrics.horiBearingY >> 6;
	entry->width = (slot->metrics.width + 63) >> 6;
	entry->height = (slot->metrics.height + 63) >> 6;
	return true;
}

static void _cjkFlushPending(struct GUIFont* font) {
	if (font->currentGlyph > 0) {
		GUIFontDrawSubmit(font);
	}
}

static void _cjkResetCache(struct GUIFont* font, struct CjkGlyphEntry* keep) {
	for (int i = 0; i < CJK_HASH_BUCKETS; ++i) {
		struct CjkGlyphEntry* entry = font->cjkBuckets[i];
		while (entry) {
			struct CjkGlyphEntry* next = entry->next;
			if (entry != keep) {
				free(entry);
			}
			entry = next;
		}
		font->cjkBuckets[i] = NULL;
	}
	font->cjkLRUHead = font->cjkLRUTail = NULL;
	font->cjkGlyphCount = 0;
	if (keep) {
		keep->next = NULL;
		keep->prevLRU = keep->nextLRU = NULL;
		font->cjkBuckets[_cjkBucketIndex(keep->codepoint)] = keep;
		font->cjkLRUHead = font->cjkLRUTail = keep;
		font->cjkGlyphCount = 1;
	}
}

static bool _cjkAtlasPlace(struct GUIFont* font, struct CjkGlyphEntry* entry, int gw, int gh) {
	if (gw > CJK_ATLAS_SIZE || gh > CJK_ATLAS_SIZE) {
		return false;
	}
	if (font->cjkAtlasX + gw > CJK_ATLAS_SIZE) {
		font->cjkAtlasX = 0;
		font->cjkAtlasY += font->cjkAtlasRowH;
		font->cjkAtlasRowH = 0;
	}
	if (font->cjkAtlasY + gh > CJK_ATLAS_SIZE) {
		_cjkFlushPending(font);
		_cjkResetCache(font, entry);
		font->cjkAtlasX = 0;
		font->cjkAtlasY = 0;
		font->cjkAtlasRowH = 0;
	}
	entry->atlasX = font->cjkAtlasX;
	entry->atlasY = font->cjkAtlasY;
	font->cjkAtlasX += gw;
	if (gh > font->cjkAtlasRowH) {
		font->cjkAtlasRowH = gh;
	}
	return true;
}

static bool _cjkRenderGlyph(struct GUIFont* font, struct CjkGlyphEntry* entry, uint32_t codepoint) {
	if (!_cjkLoadGlyph(font, codepoint)) {
		return false;
	}
	FT_GlyphSlot slot = font->cjkFace->glyph;
	if (FT_Render_Glyph(slot, FT_RENDER_MODE_NORMAL)) {
		return false;
	}
	FT_Bitmap* bitmap = &slot->bitmap;
	if (bitmap->pixel_mode != FT_PIXEL_MODE_GRAY) {
		return false;
	}

	int gw = bitmap->width;
	int gh = bitmap->rows;
	if (gw <= 0 || gh <= 0) {
		entry->width = 0;
		entry->height = 0;
		entry->state = CJK_GLYPH_BLANK;
		return true;
	}

	entry->width = gw;
	entry->height = gh;
	entry->bearingX = slot->bitmap_left;
	entry->bearingY = slot->bitmap_top;

	if (!_cjkAtlasPlace(font, entry, gw, gh)) {
		return false;
	}

	glActiveTexture(GL_TEXTURE1);
	glBindTexture(GL_TEXTURE_2D, font->cjkTexture);
	GLint oldUnpackAlignment;
	glGetIntegerv(GL_UNPACK_ALIGNMENT, &oldUnpackAlignment);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	for (int row = 0; row < gh; ++row) {
		glTexSubImage2D(GL_TEXTURE_2D, 0, entry->atlasX, entry->atlasY + row, gw, 1,
			GL_ALPHA, GL_UNSIGNED_BYTE, bitmap->buffer + row * bitmap->pitch);
	}
	glPixelStorei(GL_UNPACK_ALIGNMENT, oldUnpackAlignment);
	glActiveTexture(GL_TEXTURE0);

	entry->state = CJK_GLYPH_READY;
	return true;
}

static struct CjkGlyphEntry* _cjkGetEntry(struct GUIFont* font, uint32_t codepoint, bool render) {
	if (!font->cjkFace) {
		return NULL;
	}

	struct CjkGlyphEntry* entry = _cjkLookup(font, codepoint);
	if (entry) {
		_cjkLRUTouch(font, entry);
		if (render && entry->state == CJK_GLYPH_METRICS) {
			if (!_cjkRenderGlyph(font, entry, codepoint)) {
				entry->state = CJK_GLYPH_FAILED;
			}
		}
		return entry;
	}

	entry = _cjkAlloc(font, codepoint);
	if (!entry) {
		return NULL;
	}
	if (!_cjkLoadMetrics(font, entry, codepoint)) {
		entry->state = CJK_GLYPH_FAILED;
		return entry;
	}
	if (entry->width <= 0 || entry->height <= 0) {
		entry->state = CJK_GLYPH_BLANK;
		return entry;
	}
	if (render && !_cjkRenderGlyph(font, entry, codepoint)) {
		entry->state = CJK_GLYPH_FAILED;
	}
	return entry;
}

static int _cjkMeasureWidth(struct GUIFont* font, uint32_t codepoint) {
	if (!font->cjkFace) {
		return -1;
	}
	struct CjkGlyphEntry* entry = _cjkLookup(font, codepoint);
	if (entry) {
		if (entry->state == CJK_GLYPH_FAILED) {
			return -1;
		}
		return entry->advanceX;
	}
	if (!_cjkLoadGlyph(font, codepoint)) {
		return -1;
	}
	return font->cjkFace->glyph->advance.x >> 6;
}

static void _cjkDrawGlyph(struct GUIFont* font, int x, int y, uint32_t color, uint32_t glyph) {
	struct CjkGlyphEntry* entry = _cjkGetEntry(font, glyph, true);
	if (!entry) {
		return;
	}
	if (entry->state == CJK_GLYPH_FAILED) {
		struct GUIFontGlyphMetric metric = defaultFontMetrics['?'];
		int offset = font->currentGlyph;
		font->originData[offset][0] = x;
		font->originData[offset][1] = y - GLYPH_HEIGHT + metric.padding.top * 2;
		font->originData[offset][2] = 0;
		font->glyphData[offset][0] = ('?' & 15) * CELL_WIDTH + metric.padding.left * 2;
		font->glyphData[offset][1] = ('?' >> 4) * CELL_HEIGHT + metric.padding.top * 2;
		font->dimsData[offset][0] = CELL_WIDTH - (metric.padding.left + metric.padding.right) * 2;
		font->dimsData[offset][1] = CELL_HEIGHT - (metric.padding.top + metric.padding.bottom) * 2;
		font->transformData[0][offset][0] = 1.0f;
		font->transformData[0][offset][1] = 0.0f;
		font->transformData[1][offset][0] = 0.0f;
		font->transformData[1][offset][1] = 1.0f;
		font->colorData[offset][0] = (color & 0xFF) / 255.0f;
		font->colorData[offset][1] = ((color >> 8) & 0xFF) / 255.0f;
		font->colorData[offset][2] = ((color >> 16) & 0xFF) / 255.0f;
		font->colorData[offset][3] = ((color >> 24) & 0xFF) / 255.0f;
		font->glyphTex[offset] = 0;
		++font->currentGlyph;
		return;
	}
	if (entry->state != CJK_GLYPH_READY || entry->width <= 0) {
		return;
	}

	int offset = font->currentGlyph;
	font->originData[offset][0] = x + entry->bearingX;
	font->originData[offset][1] = y - entry->bearingY;
	font->originData[offset][2] = 0;
	font->glyphData[offset][0] = entry->atlasX;
	font->glyphData[offset][1] = entry->atlasY;
	font->dimsData[offset][0] = entry->width;
	font->dimsData[offset][1] = entry->height;
	font->transformData[0][offset][0] = 1.0f;
	font->transformData[0][offset][1] = 0.0f;
	font->transformData[1][offset][0] = 0.0f;
	font->transformData[1][offset][1] = 1.0f;
	font->colorData[offset][0] = (color & 0xFF) / 255.0f;
	font->colorData[offset][1] = ((color >> 8) & 0xFF) / 255.0f;
	font->colorData[offset][2] = ((color >> 16) & 0xFF) / 255.0f;
	font->colorData[offset][3] = ((color >> 24) & 0xFF) / 255.0f;
	font->glyphTex[offset] = 1;
	++font->currentGlyph;
}

void GUIFontDrawGlyph(struct GUIFont* font, int x, int y, uint32_t color, uint32_t glyph) {
	if (font->currentGlyph >= MAX_GLYPHS) {
		GUIFontDrawSubmit(font);
	}
	if (glyph > 0x7F) {
		_cjkDrawGlyph(font, x, y, color, glyph);
		return;
	}
	struct GUIFontGlyphMetric metric = defaultFontMetrics[glyph];
	int offset = font->currentGlyph;
	font->originData[offset][0] = x;
	font->originData[offset][1] = y - GLYPH_HEIGHT + metric.padding.top * 2;
	font->originData[offset][2] = 0;
	font->glyphData[offset][0] = (glyph & 15) * CELL_WIDTH + metric.padding.left * 2;
	font->glyphData[offset][1] = (glyph >> 4) * CELL_HEIGHT + metric.padding.top * 2;
	font->dimsData[offset][0] = CELL_WIDTH - (metric.padding.left + metric.padding.right) * 2;
	font->dimsData[offset][1] = CELL_HEIGHT - (metric.padding.top + metric.padding.bottom) * 2;
	font->transformData[0][offset][0] = 1.0f;
	font->transformData[0][offset][1] = 0.0f;
	font->transformData[1][offset][0] = 0.0f;
	font->transformData[1][offset][1] = 1.0f;
	font->colorData[offset][0] = (color & 0xFF) / 255.0f;
	font->colorData[offset][1] = ((color >> 8) & 0xFF) / 255.0f;
	font->colorData[offset][2] = ((color >> 16) & 0xFF) / 255.0f;
	font->colorData[offset][3] = ((color >> 24) & 0xFF) / 255.0f;
	font->glyphTex[offset] = 0;
	++font->currentGlyph;
}

void GUIFontDrawIcon(struct GUIFont* font, int x, int y, enum GUIAlignment align, enum GUIOrientation orient, uint32_t color, enum GUIIcon icon) {
	if (icon >= GUI_ICON_MAX) {
		return;
	}
	struct GUIIconMetric metric = defaultIconMetrics[icon];

	float hFlip = 1.0f;
	float vFlip = 1.0f;
	switch (align & GUI_ALIGN_HCENTER) {
	case GUI_ALIGN_HCENTER:
		x -= metric.width;
		break;
	case GUI_ALIGN_RIGHT:
		x -= metric.width * 2;
		break;
	}
	switch (align & GUI_ALIGN_VCENTER) {
	case GUI_ALIGN_VCENTER:
		y -= metric.height;
		break;
	case GUI_ALIGN_BOTTOM:
		y -= metric.height * 2;
		break;
	}

	switch (orient) {
	case GUI_ORIENT_HMIRROR:
		hFlip = -1.0;
		break;
	case GUI_ORIENT_VMIRROR:
		vFlip = -1.0;
		break;
	case GUI_ORIENT_0:
	default:
		// TODO: Rotate
		break;
	}
	if (font->currentGlyph >= MAX_GLYPHS) {
		GUIFontDrawSubmit(font);
	}

	int offset = font->currentGlyph;

	font->originData[offset][0] = x;
	font->originData[offset][1] = y;
	font->originData[offset][2] = 0;
	font->glyphData[offset][0] = metric.x * 2;
	font->glyphData[offset][1] = metric.y * 2 + 256;
	font->dimsData[offset][0] = metric.width * 2;
	font->dimsData[offset][1] = metric.height * 2;
	font->transformData[0][offset][0] = hFlip;
	font->transformData[0][offset][1] = 0.0f;
	font->transformData[1][offset][0] = 0.0f;
	font->transformData[1][offset][1] = vFlip;
	font->colorData[offset][0] = (color & 0xFF) / 255.0f;
	font->colorData[offset][1] = ((color >> 8) & 0xFF) / 255.0f;
	font->colorData[offset][2] = ((color >> 16) & 0xFF) / 255.0f;
	font->colorData[offset][3] = ((color >> 24) & 0xFF) / 255.0f;

	++font->currentGlyph;
}

void GUIFontDrawIconSize(struct GUIFont* font, int x, int y, int w, int h, uint32_t color, enum GUIIcon icon) {
	if (icon >= GUI_ICON_MAX) {
		return;
	}
	struct GUIIconMetric metric = defaultIconMetrics[icon];

	if (!w) {
		w = metric.width * 2;
	}
	if (!h) {
		h = metric.height * 2;
	}

	if (font->currentGlyph >= MAX_GLYPHS) {
		GUIFontDrawSubmit(font);
	}

	int offset = font->currentGlyph;

	font->originData[offset][0] = x + w / 2 - metric.width;
	font->originData[offset][1] = y + h / 2 - metric.height;
	font->originData[offset][2] = 0;
	font->glyphData[offset][0] = metric.x * 2;
	font->glyphData[offset][1] = metric.y * 2 + 256;
	font->dimsData[offset][0] = metric.width * 2;
	font->dimsData[offset][1] = metric.height * 2;
	font->transformData[0][offset][0] = w * 0.5f / metric.width;
	font->transformData[0][offset][1] = 0.0f;
	font->transformData[1][offset][0] = 0.0f;
	font->transformData[1][offset][1] = h * 0.5f / metric.height;
	font->colorData[offset][0] = (color & 0xFF) / 255.0f;
	font->colorData[offset][1] = ((color >> 8) & 0xFF) / 255.0f;
	font->colorData[offset][2] = ((color >> 16) & 0xFF) / 255.0f;
	font->colorData[offset][3] = ((color >> 24) & 0xFF) / 255.0f;
        font->glyphTex[offset] = 0;

	++font->currentGlyph;
}

static void _uploadRange(struct GUIFont* font, int first, int count) {
	glBindBuffer(GL_ARRAY_BUFFER, font->originVbo);
	glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(GLfloat) * 3 * count, &font->originData[first][0]);

	glBindBuffer(GL_ARRAY_BUFFER, font->glyphVbo);
	glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(GLfloat) * 2 * count, &font->glyphData[first][0]);

	glBindBuffer(GL_ARRAY_BUFFER, font->dimsVbo);
	glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(GLfloat) * 2 * count, &font->dimsData[first][0]);

	glBindBuffer(GL_ARRAY_BUFFER, font->transformVbo[0]);
	glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(GLfloat) * 2 * count, &font->transformData[0][first][0]);

	glBindBuffer(GL_ARRAY_BUFFER, font->transformVbo[1]);
	glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(GLfloat) * 2 * count, &font->transformData[1][first][0]);

	glBindBuffer(GL_ARRAY_BUFFER, font->colorVbo);
	glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(GLfloat) * 4 * count, &font->colorData[first][0]);
}

void GUIFontDrawSubmit(struct GUIFont* font) {
	if (font->currentGlyph <= 0) {
		return;
	}

	glUseProgram(font->program);
	glBindVertexArray(font->vao);

	glEnable(GL_BLEND);
	glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

	glUniform1i(font->texLocation, 0);

	int total = font->currentGlyph;
	int i = 0;
	while (i < total) {
		int tex = font->glyphTex[i];
		int start = i;
		while (i < total && font->glyphTex[i] == tex) {
			++i;
		}
		int count = i - start;
		_uploadRange(font, start, count);

		if (tex) {
			glActiveTexture(GL_TEXTURE0);
			glBindTexture(GL_TEXTURE_2D, font->cjkTexture);
			glUniform1f(font->cutoffLocation, 0.05f);
			glUniform3f(font->colorModulusLocation, 1.f, 1.f, 1.f);
			glDrawArraysInstanced(GL_TRIANGLE_FAN, 0, 4, count);
		} else {
			glActiveTexture(GL_TEXTURE0);
			glBindTexture(GL_TEXTURE_2D, font->font);
			glUniform1f(font->cutoffLocation, 0.1f);
			glUniform3f(font->colorModulusLocation, 0.f, 0.f, 0.f);
			glDrawArraysInstanced(GL_TRIANGLE_FAN, 0, 4, count);

			glUniform1f(font->cutoffLocation, 0.7f);
			glUniform3f(font->colorModulusLocation, 1.f, 1.f, 1.f);
			glDrawArraysInstanced(GL_TRIANGLE_FAN, 0, 4, count);
		}
	}

	font->currentGlyph = 0;

	glBindVertexArray(0);
	glUseProgram(0);
}
