# C++ コーディングルール

SunsetGraphicsEngine、SunsetStudio、SunsetAsset の 3 つに同じものを置く。変えるときは 3 つとも変える。
SunsetMathLib は単独のライブラリで、中では別の書き方でそろっているので対象にしない。

- 新しく書くコードと、手を入れたファイルから合わせる。書式だけの一括の変更はしない (履歴を追いにくくなるため)
- 名前空間の名前は、途中で混ざらないように一度にまとめて変える
- 外部のライブラリ、Windows API、C ABI の都合で守れない所は、相手に合わせる

## 名前

| 対象 | 書き方 | 例 |
|---|---|---|
| 名前空間 | 先頭を大文字 (`PascalCase`) | `Studio`、`Gfx::Rg`、`Sunset::Asset` |
| 名前空間の別名 | `.cpp` の中だけで使う短い小文字 | `namespace fs = std::filesystem;` |
| 型、列挙型の値 | `PascalCase` | `SceneObject`、`GizmoMode::Move` |
| 関数、変数、引数 | `camelCase` | `updateObjects`、`passName` |
| クラスのメンバー変数 | `m_` + `camelCase` | `m_sceneData` |
| データだけの `struct` のメンバー | `camelCase` (`m_` を付けない) | `size`、`format` |
| 定数 | `k_` + `PascalCase` | `k_MaxLights` |
| マクロ、C ABI の定数 | 大文字と `_`。`GFX_` を付ける | `GFX_MAX_RENDER_TARGETS` |
| ファイル | 中心になる型や役割の `PascalCase` | `ViewportRenderer.cpp` |

`true` / `false` を返す関数と `bool` の変数は、`is` / `has` / `can` などで意味が分かる名前にする。

## 書式

- 字下げはタブ (幅 4)。`namespace` の中も 1 段下げる。入れ子なら、その分だけ深くする
- `if` / `else if` / `else` / `for` / `while` / `switch` / `try` などの `{` は、同じ行に置く。`}` のあとに続けて `} else if (…) {`、`} else {` と書く
- `if` / `else if` / `else` / `for` / `while` には、中身が 1 文でも必ず `{}` を付ける。短いものは `if (!ok) { return false; }` と 1 行に書いてよい
- 関数、型、`namespace` の `{` は次の行に置く。1 行で済む関数とラムダは同じ行でよい

```cpp
namespace Sunset::Asset
{
	namespace
	{
		constexpr ChunkTag k_Info = chunkTag("TXIN");
	} // namespace
} // namespace Sunset::Asset
```

```cpp
void Scene::update(float dt)
{
	if (!m_ready) {
		load();
	} else if (m_paused) {
		wait();
	} else {
		step(dt);
	}
}
```

- 1 行は 120 桁を目安、140 桁を上限にする (全角は 2 桁)
- 表のような宣言は、桁をそろえてよい
- `&` と `*` は型に付ける (`const Json& json`)

`clang-format` は使わない。手でそろえた表とラムダが崩れ、2 割近い行が変わるため (2026-12-31 に確認)。
文字コードと字下げは `.editorconfig` でそろえる。

## ファイルと関数

- 1 つのファイルは 1 つの役割。600 行を目安にし、超えたら役割で分けられないか考える
- 関数は 80 行を目安にする。超えたら、名前を付けて切り出せる段階がないか考える
- 長さのためだけに分けない。順に読むほうが分かりやすいものは、そのままでよい
- 同じ処理が 2 か所に要るときは、写さずに 1 か所へ出す

## ヘッダー

- `#pragma once` を使う。`using namespace` は書かない
- 使う側に要るものだけを出す。`.cpp` の中だけで使う関数と型は、無名の `namespace` に入れる
- `#include` の順: 自分のヘッダー、同じリポジトリ、ほかのライブラリ、標準ライブラリ。まとまりの間は 1 行空ける
- クラスの中の順: 公開の型と関数 → 非公開の型 → 非公開の関数 → メンバー変数。変数の間に関数を挟まない

## 書き方

- 所有は `std::unique_ptr` などで表す。`new` / `delete` は COM などやむを得ない所だけ
- 生のポインターは「所有しない。`nullptr` かもしれない」、参照は「必ずある」
- 型の変換は `static_cast` などを使い、C 形式のキャストは書かない
- 列挙型は `enum class`
- 変えない変数、参照、メンバー関数には `const` を付ける
- `auto` は、右辺から型が分かるときか、型の名前が長いときに使う
- 警告はエラーにする (`/W4 /WX`)。消すときは範囲を絞り、理由を書く

## 失敗の伝え方

- 失敗することがある関数は `bool` を返し、理由を `std::string& error` に入れる。または `std::optional` を返す
- 例外は、投げるライブラリを呼んだ所で受け取り、外へ出さない
- 失敗したときは、前の状態のままにする。途中まで変えたものは戻す
- 画面に出す文は日本語で、何が起きたかと、どうすればよいかを書く

## スレッド

- 複数のスレッドが関わる関数と変数には、どのスレッドで触るかを必ず書く (`// UI スレッド`、`// 描画スレッド`)
- ほかのスレッドへは、参照ではなくコピーを渡す

## コメント

- 日本語で書く。ファイルの先頭に、役割と使い方を書く
- 読めば分かる処理は説明しない。理由、前提、気を付ける点を書く
- 作業の番号 (`M5-4` など) や「前は〜だった」は書かない。経緯は git と設計文書に任せる
- コードを変えたら、同じ変更の中でコメントも直す
