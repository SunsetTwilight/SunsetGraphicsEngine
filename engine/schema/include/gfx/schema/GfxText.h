#pragma once
// ============================================================
//  gfx/schema/GfxText.h
//
//  言語で変わるメッセージ。文は GfxMessages.def のテーブルに書き、コードは ID と値で作る:
//    error(path, gfxText(GfxMsg::ParameterMissing, name));
//
//  結果は std::string。どの形にするかは gfxSetTextMode で決める:
//    Japanese / English   その言語の文 (既定は Japanese)
//    Encoded              ID と値を制御文字で囲んだ形。ほかの文字列とつなげてもよい。アプリが gfxTextParse で戻し、
//                         自分のテーブルで文にする (出したあとに言語を切り替えたいエディター用)
//
//  設定は DLL ごとに別なので、アプリは GraphicsEngine::setTextMode を使う (本体とバックエンドの DLL にも伝える)。
//  ヘッダーだけで、GPU は使わない。
// ============================================================

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

enum class GfxTextMode : uint32_t { Japanese, English, Encoded };

// 文に入る値の数 (一番大きい番号 + 1)。書き方の間違いは throw で、コンパイル時ならエラーになる
constexpr int gfxTextArgCount(std::string_view text)
{
	int count = 0, next = 0;
	for (size_t i = 0; i < text.size(); ++i) {
		if (text[i] != '{' && text[i] != '}') {
			continue;
		}
		if (i + 1 < text.size() && text[i + 1] == text[i]) {   // {{ と }}
			++i;
			continue;
		}
		if (text[i] == '}') { throw "対になる { がない"; }
		int index = 0, digits = 0;
		for (++i; i < text.size() && text[i] >= '0' && text[i] <= '9'; ++i, ++digits) {
			index = index * 10 + (text[i] - '0');
		}
		if (i >= text.size() || text[i] != '}') { throw "{} の中は番号だけ"; }
		if (digits == 0) { index = next++; }
		count = index + 1 > count ? index + 1 : count;
	}
	return count;
}

// {} に値を入れる ({} は順番、{1} は番号、{{ と }} は文字)
inline std::string gfxTextFormat(std::string_view text, const std::vector<std::string>& args)
{
	std::string out;
	size_t      next = 0;
	for (size_t i = 0; i < text.size(); ++i) {
		const char c = text[i];
		if (c != '{' && c != '}') {
			out += c;
			continue;
		}
		if (i + 1 < text.size() && text[i + 1] == c) {
			out += c;
			++i;
			continue;
		}
		size_t index = 0, digits = 0;
		for (++i; i < text.size() && text[i] != '}'; ++i, ++digits) {
			index = index * 10 + static_cast<size_t>(text[i] - '0');
		}
		if (digits == 0) { index = next++; }
		if (index < args.size()) { out += args[index]; }
	}
	return out;
}

template<int ArgCount>
struct GfxMessageKey
{
	int index;   // テーブルの何行目か
};

namespace GfxTextDetail
{
	enum class MessageIndex
	{
#define GFX_MESSAGE(id, ja, en) id,
#include "gfx/schema/GfxMessages.def"
#undef GFX_MESSAGE
	};

	struct Row
	{
		const char* id;
		const char* text[2];   // Japanese, English
	};

	inline constexpr Row k_Rows[] = {
#define GFX_MESSAGE(id, ja, en) { #id, { ja, en } },
#include "gfx/schema/GfxMessages.def"
#undef GFX_MESSAGE
	};

	inline std::atomic<GfxTextMode> g_mode{ GfxTextMode::Japanese };

	// Encoded の区切り: 始まり ID (区切り 値)* 終わり
	inline constexpr char k_Begin = '\x02', k_Separator = '\x1f', k_End = '\x03';

	template<class T>
	std::string argument(const T& v)
	{
		if constexpr (std::is_same_v<T, char>) {
			return std::string(1, v);
		} else if constexpr (std::is_arithmetic_v<T>) {
			return std::to_string(v);
		} else {
			return std::string(v);
		}
	}

	inline std::string make(int index, const std::vector<std::string>& args)
	{
		const Row&        row  = k_Rows[index];
		const GfxTextMode mode = g_mode.load(std::memory_order_relaxed);
		if (mode != GfxTextMode::Encoded) {
			return gfxTextFormat(row.text[mode == GfxTextMode::English ? 1 : 0], args);
		}
		std::string out = k_Begin + std::string(row.id);
		for (const auto& a : args) { (out += k_Separator) += a; }
		return out += k_End;
	}
} // namespace GfxTextDetail

namespace GfxMsg
{
#define GFX_MESSAGE(id, ja, en)                                                                   \
	static_assert(gfxTextArgCount(ja) == gfxTextArgCount(en), #id ": 値の数が言語どうしで違います"); \
	inline constexpr GfxMessageKey<gfxTextArgCount(ja)> id { static_cast<int>(GfxTextDetail::MessageIndex::id) };
#include "gfx/schema/GfxMessages.def"
#undef GFX_MESSAGE
} // namespace GfxMsg

// この DLL / 実行ファイルの中だけに効く。どのスレッドからでもよい
inline void gfxSetTextMode(GfxTextMode mode) { GfxTextDetail::g_mode.store(mode, std::memory_order_relaxed); }

template<int ArgCount, class... Args>
std::string gfxText(GfxMessageKey<ArgCount> key, const Args&... args)
{
	static_assert(sizeof...(Args) == ArgCount, "文の {} の数と、渡した値の数が違います");
	return GfxTextDetail::make(key.index, { GfxTextDetail::argument(args)... });
}

// Encoded の文字列を分けたもの。id が空ならただの文字列 (raw)、あれば GfxMessages.def の ID と値
struct GfxTextPart
{
	std::string                           id;
	std::string                           raw;
	std::vector<std::vector<GfxTextPart>> args;   // 値も、文字列とメッセージの並び
};

namespace GfxTextDetail
{
	// nested: 値の中 (区切りか終わりで止まる)。形が崩れていれば ok = false
	inline std::vector<GfxTextPart> parse(std::string_view s, size_t& i, bool nested, bool& ok)
	{
		std::vector<GfxTextPart> out;
		while (i < s.size() && ok) {
			if (nested && (s[i] == k_Separator || s[i] == k_End)) {
				return out;
			}
			GfxTextPart part;
			if (s[i] != k_Begin) {
				while (i < s.size() && s[i] != k_Begin && !(nested && (s[i] == k_Separator || s[i] == k_End))) { part.raw += s[i++]; }
			} else {
				for (++i; i < s.size() && s[i] != k_Separator && s[i] != k_End; ++i) { part.id += s[i]; }
				while (i < s.size() && s[i] == k_Separator && ok) { part.args.push_back(parse(s, ++i, true, ok)); }
				ok = ok && i < s.size() && s[i] == k_End && !part.id.empty();
				++i;
			}
			out.push_back(std::move(part));
		}
		ok = ok && !nested;
		return out;
	}

	inline std::string plain(const std::vector<GfxTextPart>& parts, bool english)
	{
		std::string out;
		for (const auto& p : parts) {
			const Row* row = nullptr;
			for (const Row& r : k_Rows) {
				if (p.id == r.id) { row = &r; }
			}
			std::vector<std::string> args;
			for (const auto& a : p.args) { args.push_back(plain(a, english)); }
			out += row ? gfxTextFormat(row->text[english ? 1 : 0], args) : p.id + p.raw;
		}
		return out;
	}
} // namespace GfxTextDetail

// 形が崩れていれば、全体をただの文字列として返す
inline std::vector<GfxTextPart> gfxTextParse(std::string_view text)
{
	size_t i  = 0;
	bool   ok = true;
	auto   parts = GfxTextDetail::parse(text, i, false, ok);
	if (!ok) {
		parts.assign(1, { {}, std::string(text), {} });
	}
	return parts;
}

// Encoded の文字列を、読める文にする (標準エラー出力に書くときなど)。ほかの形ならそのまま
inline std::string gfxTextPlain(std::string_view text, bool english = false)
{
	return GfxTextDetail::plain(gfxTextParse(text), english);
}
