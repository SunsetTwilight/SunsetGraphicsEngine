// ============================================================
//  engine/rendergraph/src/Compiler.cpp
// ============================================================
#include "gfx/rendergraph/Compiler.h"
#include "gfx/schema/GfxText.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <queue>
#include <set>
#include <unordered_map>

namespace Gfx::Rg
{
	// ============================================================
	//  公開の小さな関数
	// ============================================================
	GfxResourceState requiredState(PassType type, Access access)
	{
		switch (access) {
		case Access::SRV:
			return type == PassType::Compute ? GfxResourceState::NonPixelShaderResource : GfxResourceState::AllShaderResource;
		case Access::UAV:          return GfxResourceState::UnorderedAccess;
		case Access::RTV:          return GfxResourceState::RenderTarget;
		case Access::DSV:          return GfxResourceState::DepthWrite;
		case Access::DSVRead:      return GfxResourceState::DepthRead;
		case Access::CopySrc:      return GfxResourceState::CopySource;
		case Access::CopyDst:      return GfxResourceState::CopyDest;
		case Access::IndirectArgs: return GfxResourceState::IndirectArgument;
		case Access::ResolveSrc:   return GfxResourceState::ResolveSource;
		case Access::ResolveDst:   return GfxResourceState::ResolveDest;
		}
		return GfxResourceState::Common;
	}

	bool isDepthFormat(GfxFormat f)
	{
		return f == GfxFormat::D32_Float || f == GfxFormat::D24_Unorm_S8_Uint
		    || f == GfxFormat::D16_Unorm || f == GfxFormat::D32_Float_S8X24_Uint;
	}

	std::vector<Diagnostic> CompiledGraph::errors() const
	{
		std::vector<Diagnostic> out;
		for (const auto& d : diagnostics) {
			if (d.severity == Diagnostic::Severity::Error) {
				out.push_back(d);
			}
		}
		return out;
	}

	std::vector<Diagnostic> CompiledGraph::warnings() const
	{
		std::vector<Diagnostic> out;
		for (const auto& d : diagnostics) {
			if (d.severity == Diagnostic::Severity::Warning) {
				out.push_back(d);
			}
		}
		return out;
	}

	const ResourceDesc* CompiledGraph::resourceDesc(const GraphDesc& graph, const ResourceInfo& info) const
	{
		if (info.descIndex < 0) {
			return nullptr;
		}
		const size_t d = static_cast<size_t>(info.descIndex);
		if (d < graph.resources.size()) {
			return &graph.resources[d];
		}
		return d - graph.resources.size() < generated.size() ? &generated[d - graph.resources.size()] : nullptr;
	}

	const ResourceInfo* CompiledGraph::findResource(const std::string& name) const
	{
		for (const auto& r : resources) {
			if (r.name == name) {
				return &r;
			}
		}
		return nullptr;
	}

	int32_t CompiledGraph::indexOfPass(const std::string& name) const
	{
		for (size_t i = 0; i < passes.size(); ++i) {
			if (passes[i].name == name) {
				return static_cast<int32_t>(i);
			}
		}
		return -1;
	}

	std::vector<std::string> CompiledGraph::skippedNames(SkippedPass::Reason reason) const
	{
		std::vector<std::string> out;
		for (const auto& s : skipped) {
			if (s.reason == reason) {
				out.push_back(s.name);
			}
		}
		return out;
	}

	// ============================================================
	//  コンパイル
	// ============================================================
	namespace
	{
		bool isInputAccess(Access a)
		{
			return a == Access::SRV || a == Access::UAV || a == Access::DSVRead || a == Access::CopySrc
			    || a == Access::IndirectArgs || a == Access::ResolveSrc;
		}
		bool isOutputAccess(Access a)
		{
			return a == Access::RTV || a == Access::DSV || a == Access::UAV || a == Access::CopyDst || a == Access::ResolveDst;
		}
		bool isCopyAccess(Access a)
		{
			return a == Access::CopySrc || a == Access::CopyDst || a == Access::ResolveSrc || a == Access::ResolveDst;
		}
		// シェーダーから参照するので bind が要る使い方
		bool needsBind(PassType type, Access a)
		{
			return type != PassType::Copy && (a == Access::SRV || a == Access::UAV);
		}

		std::string refName(const PassResourceRef& r)
		{
			return r.as == Access::RTV ? "RTV" + std::to_string(r.rtvIndex) : nameOf(r.as);
		}

		std::string replaceAll(std::string s, const std::string& from, const std::string& to)
		{
			if (from.empty()) { return s; }
			for (size_t pos = s.find(from); pos != std::string::npos; pos = s.find(from, pos + to.size())) {
				s.replace(pos, from.size(), to);
			}
			return s;
		}

		// 1 つのパスでの、1 つのサブリソースの使い方をまとめたもの
		struct SubUse
		{
			bool             read  = false;
			bool             write = false;
			bool             uav   = false;
			GfxResourceState state = GfxResourceState::Common;
			std::string      first;   // 最初の使い方の名前 (診断用)
			std::string      path;    // 最初に参照した場所
		};

		// 展開したパス
		struct ExpPass
		{
			uint32_t    descIndex = 0;
			std::string name;
			int32_t     iteration = -1;
			PassDesc    d;          // 変数を値に置き換えたもの
			std::string path;       // "passes[Name[k]]"
		};

		// ディスクリプタテーブルの offset の位置にあるディスクリプタの種類。範囲外なら false
		bool tableTypeAt(const GfxBindingLayoutDesc& layout, const GfxRootParameter& p, uint32_t offset,
		                 GfxDescriptorRangeType& out, uint64_t& tableSize)
		{
			uint64_t cursor = 0;
			tableSize = 0;
			bool found = false;
			for (uint32_t i = 0; i < p.numRanges; ++i) {
				const uint32_t ri = p.firstRange + i;
				if (ri >= layout.numRanges || ri >= GFX_MAX_DESCRIPTOR_RANGES) {
					break;
				}
				const GfxDescriptorRange& r = layout.ranges[ri];
				const uint64_t start = r.offsetInDescriptorsFromTableStart == GFX_DESCRIPTOR_RANGE_OFFSET_APPEND
					? cursor : r.offsetInDescriptorsFromTableStart;
				const uint64_t count = r.numDescriptors == GFX_UNBOUNDED_DESCRIPTOR_COUNT ? 0xFFFFFFFFull : r.numDescriptors;
				if (!found && offset >= start && offset < start + count) {
					out   = r.rangeType;
					found = true;
				}
				cursor    = start + count;
				tableSize = std::max(tableSize, cursor);
			}
			return found;
		}

		const char* rangeTypeName(GfxDescriptorRangeType t)
		{
			switch (t) {
			case GfxDescriptorRangeType::SRV:     return "SRV";
			case GfxDescriptorRangeType::UAV:     return "UAV";
			case GfxDescriptorRangeType::CBV:     return "CBV";
			case GfxDescriptorRangeType::Sampler: return "Sampler";
			}
			return "?";
		}

		class Compiler
		{
		public:
			Compiler(const GraphDesc& g, const CompileOptions& o) : m_g(g), m_opt(o) {}

			CompiledGraph run()
			{
				resolveParameters();
				collectResources();
				generatePortResources();
				expandPasses();
				for (uint32_t e = 0; e < m_passes.size(); ++e) {
					analyzePass(e);
				}
				buildDependencies();
				cull();
				if (!sortPasses()) {
					return finish();
				}
				simulate();
				return finish();
			}

		private:
			void error(const std::string& path, const std::string& msg)
			{
				m_out.diagnostics.push_back({ Diagnostic::Severity::Error, path, msg });
			}
			void warning(const std::string& path, const std::string& msg)
			{
				m_out.diagnostics.push_back({ Diagnostic::Severity::Warning, path, msg });
			}

			// ---- 0. パラメーター ----
			void resolveParameters()
			{
				std::set<std::string> names;
				for (const auto& p : m_g.parameters) {
					if (p.name.empty() || !names.insert(p.name).second) {
						error("parameters." + p.name, gfxText(GfxMsg::ParameterNameBad));
						continue;
					}
					m_params[p.name] = p;
				}
				for (const auto& [name, value] : m_opt.parameters) {
					auto it = m_params.find(name);
					if (it == m_params.end()) {
						warning("parameters." + name, gfxText(GfxMsg::OverrideIgnored));
						continue;
					}
					it->second.value = value;
				}
				for (const auto& [name, p] : m_params) {
					m_out.parameters[name] = p.value;
				}
			}

			// ---- 1. リソース ----
			void collectResources()
			{
				for (size_t i = 0; i < m_g.resources.size(); ++i) {
					const ResourceDesc& r = m_g.resources[i];
					const std::string path = "resources." + r.name;
					if (r.name.empty()) { error("resources", gfxText(GfxMsg::ResourceNoName)); continue; }
					if (m_resIndex.count(r.name)) { error(path, gfxText(GfxMsg::ResourceDuplicate)); continue; }
					if (r.name.find('@') != std::string::npos) {
						error(path, gfxText(GfxMsg::NameHasAt));
					}
					if (isImportedName(r.name) && r.kind != ResourceKind::Imported) {
						error(path, gfxText(GfxMsg::NameIsImport));
					}

					if (r.kind == ResourceKind::Texture) {
						if (r.format == GfxFormat::Unknown) {
							error(path + ".format", gfxText(GfxMsg::TextureNoFormat));
						}
						if (r.size.relative && !(r.size.scale > 0.0f)) {
							error(path + ".size.relative", gfxText(GfxMsg::RatioPositive));
						}
						if (!r.size.relative && (r.size.width == 0 || r.size.height == 0)) {
							error(path + ".size", gfxText(GfxMsg::SizeAtLeastOne));
						}
						const uint32_t s = r.sampleCount;
						if (s != 1 && s != 2 && s != 4 && s != 8 && s != 16 && s != 32) {
							error(path + ".samples", gfxText(GfxMsg::SampleCountChoice));
						}
						if (s > 1 && r.mipLevels > 1) {
							error(path + ".mips", gfxText(GfxMsg::MsaaNoMips));
						}
						if (s > 1 && r.dimension == TextureDimension::Tex3D) {
							error(path + ".samples", gfxText(GfxMsg::Tex3DNoMsaa));
						}
						if (r.dimension == TextureDimension::Tex3D && r.arraySize != 1) {
							error(path + ".array", gfxText(GfxMsg::Tex3DNoArray));
						}
						if (r.dimension != TextureDimension::Tex3D && r.depth != 1) {
							error(path + ".depth", gfxText(GfxMsg::DepthOnly3D));
						}
						if (r.dimension == TextureDimension::Cube && !r.size.relative && r.size.width != r.size.height) {
							error(path + ".size", gfxText(GfxMsg::CubeSquare));
						}
						if (r.clear.hasDepth && !isDepthFormat(r.format)) {
							warning(path + ".clear.depth", gfxText(GfxMsg::ClearDepthIgnored));
						}
					}
					if (r.kind == ResourceKind::Buffer && r.byteSize == 0) {
						error(path + ".bytes", gfxText(GfxMsg::BufferNoSize));
					}
					if (r.history) {
						if (r.kind != ResourceKind::Texture) {
							error(path + ".history", gfxText(GfxMsg::HistoryTextureOnly));
						} else if (r.mipLevels != 1 || r.layers() != 1) {
							error(path + ".history", gfxText(GfxMsg::HistoryNoMips));
						}
					}

					ResourceInfo info;
					info.name      = r.name;
					info.kind      = r.kind;
					info.descIndex = static_cast<int32_t>(i);
					info.mips      = std::max(1u, r.mips());
					info.layers    = std::max(1u, r.layers());
					m_resIndex[r.name] = static_cast<uint32_t>(m_out.resources.size());
					m_out.resources.push_back(info);
				}
			}

			// 参照されたリソースの位置 (宣言していないインポートと name@prev はここで加える)。見つからなければ -1
			int32_t resolve(const std::string& name, const std::string& path)
			{
				auto it = m_resIndex.find(name);
				if (it != m_resIndex.end()) {
					return static_cast<int32_t>(it->second);
				}
				std::string base;
				if (isPrevName(name, &base)) {
					auto bi = m_resIndex.find(base);
					const ResourceDesc* rd = bi != m_resIndex.end() ? descOf(bi->second) : nullptr;
					if (!rd || !rd->history) {
						error(path, gfxText(GfxMsg::NotHistory, base));
						return -1;
					}
					ResourceInfo info;
					info.name      = name;
					info.kind      = rd->kind;
					info.descIndex = m_out.resources[bi->second].descIndex;
					info.historyOf = static_cast<int32_t>(bi->second);
					m_resIndex[name] = static_cast<uint32_t>(m_out.resources.size());
					m_out.resources.push_back(info);
					return static_cast<int32_t>(m_out.resources.size() - 1);
				}
				if (isImportedName(name)) {
					ResourceInfo info;
					info.name = name;
					info.kind = ResourceKind::Imported;
					m_resIndex[name] = static_cast<uint32_t>(m_out.resources.size());
					m_out.resources.push_back(info);
					return static_cast<int32_t>(m_out.resources.size() - 1);
				}
				error(path, gfxText(GfxMsg::ResourceUndeclared, name));
				return -1;
			}

			const ResourceDesc* descOf(uint32_t resource) const
			{
				return m_out.resourceDesc(m_g, m_out.resources[resource]);
			}

			// 未接続の出力の書き先 (パス専用のテクスチャ) を作る。名前は "<パス>.<定義名>" (なければ "<パス>.out<番号>")。
			// 大きさは出力と同じ、フォーマットは参照の format (なければ RTV / UAV は R16G16B16A16_Float、DSV は D32_Float)
			// 未接続にできる入力 / 出力: 入力の SRV / UAV (0 を読む) と、出力の RTV / UAV / DSV (パス専用のテクスチャに書く)
			static bool canBeUnconnected(const PassResourceRef& r, bool output)
			{
				return output ? (r.as == Access::RTV || r.as == Access::UAV || r.as == Access::DSV) : (r.as == Access::SRV || r.as == Access::UAV);
			}

			void generatePortResources()
			{
				for (size_t pi = 0; pi < m_g.passes.size(); ++pi) {
					const PassDesc& p = m_g.passes[pi];
					if (!p.enabled) {
						continue;
					}
					for (size_t oi = 0; oi < p.outputs.size(); ++oi) {
						const PassResourceRef& r = p.outputs[oi];
						if (!r.res.empty() || !canBeUnconnected(r, true)) {
							continue;
						}
						const std::string name = p.name + "." + (r.name.empty() ? "out" + std::to_string(oi) : r.name);
						const std::string path = "passes[" + p.name + "].outputs[" + std::to_string(oi) + "]";
						if (m_resIndex.count(name)) {
							error(path + ".name", gfxText(GfxMsg::OpenOutputName, name));
							continue;
						}
						ResourceDesc d;
						d.name   = name;
						d.kind   = ResourceKind::Texture;
						d.format = r.viewFormat != GfxFormat::Unknown ? r.viewFormat
						         : r.as == Access::DSV                ? GfxFormat::D32_Float
						                                              : GfxFormat::R16G16B16A16_Float;
						d.size.relative = true;
						d.size.scale    = 1.0f;
						if (r.as == Access::DSV) {
							d.clear.hasDepth = true;
							d.clear.depth    = 1.0f;
						}
						ResourceInfo info;
						info.name      = name;
						info.kind      = ResourceKind::Texture;
						info.descIndex = static_cast<int32_t>(m_g.resources.size() + m_out.generated.size());
						m_out.generated.push_back(d);
						m_resIndex[name] = static_cast<uint32_t>(m_out.resources.size());
						m_out.resources.push_back(info);
						m_portRes[{ pi, oi }] = name;
					}
				}
			}

			// ---- 2. パスの展開 (when / repeat) ----
			bool evalCondition(const std::string& when, const std::string& path, bool& out)
			{
				const bool neg  = !when.empty() && when[0] == '!';
				const std::string name = neg ? when.substr(1) : when;
				auto it = m_params.find(name);
				if (it == m_params.end()) {
					error(path, gfxText(GfxMsg::ParameterMissing, name));
					return false;
				}
				out = (it->second.value != 0) != neg;
				return true;
			}

			bool resolveIndex(IndexValue& v, const ExpPass& e, const PassDesc& src, const std::string& path)
			{
				if (!v.usesVar()) {
					return true;
				}
				if (!src.repeat.set) {
					error(path, gfxText(GfxMsg::VariableNeedsRepeat, v.var));
					return false;
				}
				if (v.var != src.repeat.var) {
					error(path, gfxText(GfxMsg::VariableMissing, v.var, src.repeat.var));
					return false;
				}
				const int32_t value = e.iteration + v.add;
				if (value < 0) {
					error(path, gfxText(GfxMsg::IndexNegative, formatIndexExpr(v), e.iteration));
					return false;
				}
				v = IndexValue::fixed(value);
				return true;
			}

			void expandPasses()
			{
				std::set<std::string> names;
				for (size_t i = 0; i < m_g.passes.size(); ++i) {
					const PassDesc& p = m_g.passes[i];
					const uint32_t  pi = static_cast<uint32_t>(i);
					if (p.name.empty()) { error("passes[" + std::to_string(i) + "]", gfxText(GfxMsg::PassNoName)); continue; }
					const std::string basePath = "passes[" + p.name + "]";
					if (!names.insert(p.name).second) { error(basePath, gfxText(GfxMsg::PassDuplicate)); continue; }
					if (p.name.find('[') != std::string::npos) {
						error(basePath, gfxText(GfxMsg::PassNameBracket));
					}
					m_baseNames.insert(p.name);

					if (!p.enabled) {
						m_out.skipped.push_back({ p.name, pi, SkippedPass::Reason::Disabled });
						continue;
					}
					// 未接続にできない入力 / 出力 (コピー元 / 先、間接描画の引数など) が未接続なら、このパスだけ飛ばす
					{
						std::string missing;
						for (const auto* refs : { &p.inputs, &p.outputs }) {
							for (const PassResourceRef& r : *refs) {
								if (r.res.empty() && !canBeUnconnected(r, refs == &p.outputs) && missing.empty()) {
									missing = (r.name.empty() ? nameOf(r.as) : r.name + " (" + nameOf(r.as) + ")");
								}
							}
						}
						if (!missing.empty()) {
							warning(basePath, gfxText(GfxMsg::PassSkippedOpen, missing));
							m_out.skipped.push_back({ p.name, pi, SkippedPass::Reason::Unconnected });
							continue;
						}
					}
					if (!p.when.empty()) {
						bool on = false;
						if (!evalCondition(p.when, basePath + ".when", on)) {
							continue;
						}
						if (!on) {
							m_out.skipped.push_back({ p.name, pi, SkippedPass::Reason::Condition });
							continue;
						}
					}

					uint32_t count = 1;
					if (p.repeat.set) {
						count = p.repeat.count;
						if (!p.repeat.countParam.empty()) {
							auto it = m_params.find(p.repeat.countParam);
							if (it == m_params.end()) {
								error(basePath + ".repeat.count", gfxText(GfxMsg::ParameterMissing, p.repeat.countParam));
								continue;
							}
							if (it->second.isBool)    {
								error(basePath + ".repeat.count", gfxText(GfxMsg::ParameterNotInteger, p.repeat.countParam));
								continue;
							}
							if (it->second.value < 0 || it->second.value > 4096) {
								error(basePath + ".repeat.count", gfxText(GfxMsg::RepeatRange));
								continue;
							}
							count = static_cast<uint32_t>(it->second.value);
						}
						if (p.repeat.var.empty()) {
							error(basePath + ".repeat.var", gfxText(GfxMsg::VariableNoName));
						}
						if (count == 0) {
							m_out.skipped.push_back({ p.name, pi, SkippedPass::Reason::Condition });
							continue;
						}
					}

					for (uint32_t k = 0; k < count; ++k) {
						ExpPass e;
						e.descIndex = pi;
						e.iteration = p.repeat.set ? p.repeat.start + static_cast<int32_t>(k) : -1;
						e.name      = p.repeat.set ? p.name + "[" + std::to_string(k) + "]" : p.name;
						e.path      = "passes[" + e.name + "]";
						e.d         = p;
						e.d.name    = e.name;
						e.d.repeat  = {};
						e.d.when.clear();
						if (p.repeat.set) {
							e.d.view = replaceAll(p.view, "{" + p.repeat.var + "}", std::to_string(e.iteration));
						}
						for (size_t oi = 0; oi < e.d.outputs.size(); ++oi) {
							if (auto it = m_portRes.find({ pi, oi }); it != m_portRes.end()) {
								e.d.outputs[oi].res = it->second;
								if (e.d.outputs[oi].load == LoadOp::Load && e.d.outputs[oi].as != Access::UAV) {
									e.d.outputs[oi].load = LoadOp::Clear;   // パス専用のテクスチャは前の中身を持たない
								}
							}
						}
						bool good = true;
						for (const char* key : { "inputs", "outputs" }) {
							auto& refs = std::string(key) == "inputs" ? e.d.inputs : e.d.outputs;
							for (size_t r = 0; r < refs.size(); ++r) {
								const std::string rp = e.path + "." + key + "[" + std::to_string(r) + "]";
								good &= resolveIndex(refs[r].mip, e, p, rp + ".mip");
								good &= resolveIndex(refs[r].slice, e, p, rp + ".slice");
							}
						}
						if (!good) {
							break;   // 同じ間違いを繰り返しの数だけ出さない
						}
						m_byBase[p.name].push_back(static_cast<uint32_t>(m_passes.size()));
						m_passByName[e.name] = static_cast<uint32_t>(m_passes.size());
						m_passes.push_back(std::move(e));
					}
				}
				resolveAutoLoad();
				m_uses.resize(m_passes.size());
			}

			// load = Auto を決める: 前のパスが同じ所 (リソース、mip、スライス) を書いていれば Load、なければ Clear
			void resolveAutoLoad()
			{
				auto overlaps = [](const IndexValue& a, uint32_t an, const IndexValue& b, uint32_t bn) {
					return a.all() || b.all() || (a.value < b.value + static_cast<int32_t>(bn) && b.value < a.value + static_cast<int32_t>(an));
				};
				for (size_t ei = 0; ei < m_passes.size(); ++ei) {
					for (auto& out : m_passes[ei].d.outputs) {
						if (out.load != LoadOp::Auto || (out.as != Access::RTV && out.as != Access::DSV)) {
							continue;
						}
						bool written = false;
						for (size_t k = 0; k < ei && !written; ++k) {
							for (const auto& o : m_passes[k].d.outputs) {
								written |= o.res == out.res && overlaps(o.mip, o.mipCount, out.mip, out.mipCount) && overlaps(o.slice, o.sliceCount, out.slice, out.sliceCount);
							}
						}
						out.load = written ? LoadOp::Load : LoadOp::Clear;
					}
				}
			}

			// ---- 3. 検証と、パスごとの使い方 ----
			struct Range { uint32_t m0 = 0, mc = 1, s0 = 0, sc = 1; };

			// 参照のサブリソースの範囲。間違っていれば false
			bool rangeOf(const PassResourceRef& r, const ResourceInfo& info, const ResourceDesc* rd, const std::string& path, Range& out)
			{
				const bool sub = !r.mip.all() || !r.slice.all();
				if (!rd || rd->kind != ResourceKind::Texture || info.isPrev()) {
					if (sub) {
						const std::string why = !rd || info.imported() ? gfxText(GfxMsg::AnImport) : info.isPrev() ? gfxText(GfxMsg::PreviousFrame) : gfxText(GfxMsg::ABuffer);
						error(path, gfxText(GfxMsg::NoSubresource, why));
						return false;
					}
					out = {};
					return true;
				}
				if (rd->dimension == TextureDimension::Tex3D && !r.slice.all()) {
					error(path + ".slice", gfxText(GfxMsg::Tex3DNoSlice));
					return false;
				}
				out.m0 = r.mip.all() ? 0 : static_cast<uint32_t>(r.mip.value);
				out.mc = r.mip.all() ? info.mips : r.mipCount;
				out.s0 = r.slice.all() ? 0 : static_cast<uint32_t>(r.slice.value);
				out.sc = r.slice.all() ? info.layers : r.sliceCount;
				if (out.m0 + out.mc > info.mips) {
					error(path + ".mip", gfxText(GfxMsg::MipMissing, out.m0, (out.mc > 1 ? "-" + std::to_string(out.m0 + out.mc - 1) : ""), r.res, info.mips));
					return false;
				}
				if (out.s0 + out.sc > info.layers) {
					error(path + ".slice", gfxText(GfxMsg::SliceMissing, out.s0, (out.sc > 1 ? "-" + std::to_string(out.s0 + out.sc - 1) : ""), r.res, info.layers));
					return false;
				}
				if ((r.as == Access::RTV || r.as == Access::DSV || r.as == Access::DSVRead) && out.mc != 1) {
					error(path + ".mip", gfxText(GfxMsg::NeedOneMip, refName(r), r.res, info.mips));
					return false;
				}
				return true;
			}

			void checkRegion(const Region& r, const std::string& path)
			{
				if (!r.set) { return; }
				if (!(r.width > 0) || !(r.height > 0)) {
					error(path, gfxText(GfxMsg::SizePositive));
				}
				if (r.x < 0 || r.y < 0) {
					error(path, gfxText(GfxMsg::XyNotNegative));
				}
				if (r.relative && (r.x + r.width > 1.0001f || r.y + r.height > 1.0001f)) {
					error(path, gfxText(GfxMsg::RatioInside));
				}
			}

			void analyzePass(uint32_t ei)
			{
				const ExpPass&     e    = m_passes[ei];
				const PassDesc&    p    = e.d;
				const std::string& path = e.path;
				auto& uses = m_uses[ei];   // リソース → (サブリソース → 使い方)

				// ---- パイプラインと内容 ----
				if (p.type != PassType::Copy && p.pipeline.empty()) {
					error(path + ".pipeline", gfxText(GfxMsg::PassNoPipeline));
				}
				if (p.type == PassType::Copy && !p.pipeline.empty()) {
					warning(path + ".pipeline", gfxText(GfxMsg::CopyNoPipeline));
				}
				const ContentKind ck = p.content.kind;
				if (p.type == PassType::Raster && (ck == ContentKind::Dispatch || ck == ContentKind::DispatchIndirect)) {
					error(path + ".content", gfxText(GfxMsg::RasterNoDispatch));
				}
				if (p.type == PassType::Compute && (ck == ContentKind::DrawList || ck == ContentKind::Fullscreen || ck == ContentKind::DrawIndirect)) {
					error(path + ".content", gfxText(GfxMsg::ComputeNoDraw));
				}
				if (p.type != PassType::Copy && ck == ContentKind::None) {
					warning(path + ".content", gfxText(GfxMsg::PassNoContent));
				}
				if (p.type == PassType::Copy && ck != ContentKind::None && ck != ContentKind::Custom) {
					warning(path + ".content", gfxText(GfxMsg::CopyNoContent));
				}
				if (ck == ContentKind::DrawIndirect || ck == ContentKind::DispatchIndirect) {
					auto hasIndirectInput = [&](const std::string& res) {
						return std::any_of(p.inputs.begin(), p.inputs.end(), [&](const PassResourceRef& r) { return r.res == res && r.as == Access::IndirectArgs; });
					};
					const std::string ip = path + ".content." + nameOf(ck);
					if (p.content.indirect.args.empty()) {
						error(ip + ".args", gfxText(GfxMsg::NoArgumentBuffer));
					} else if (!hasIndirectInput(p.content.indirect.args)) {
						error(ip + ".args", gfxText(GfxMsg::NeedIndirectInput, p.content.indirect.args));
					}
					if (!p.content.indirect.count.empty() && !hasIndirectInput(p.content.indirect.count)) {
						error(ip + ".count", gfxText(GfxMsg::NeedIndirectInput, p.content.indirect.count));
					}
				}
				if (p.type != PassType::Raster && (p.viewport.set || p.scissor.set)) {
					warning(path + ".viewport", gfxText(GfxMsg::ViewportRasterOnly));
				}
				checkRegion(p.viewport, path + ".viewport");
				checkRegion(p.scissor, path + ".scissor");

				// ---- 入力と出力 ----
				std::set<uint32_t> rtvIndices;
				bool hasDSV = false, hasTarget = false;

				auto use = [&](const PassResourceRef& r, const std::string& refPath, bool output) {
					if (r.res.empty()) {
						// 未接続の入力: SRV / UAV だけ (空の記述子をつなぐ)。出力は generatePortResources が書き先を作る
						if (output || (r.as != Access::SRV && r.as != Access::UAV)) {
							error(refPath + ".res", output ? gfxText(GfxMsg::OutputMustConnect, nameOf(r.as))
							                               : gfxText(GfxMsg::InputMustConnect, nameOf(r.as)));
							return;
						}
						if (p.type == PassType::Copy) {
							error(refPath + ".as", gfxText(GfxMsg::CopyAccessOnly));
						} else if (needsBind(p.type, r.as) && !r.bind.valid()) {
							error(refPath + ".bind", gfxText(GfxMsg::BindMissingHelp));
						}
						return;
					}
					const int32_t ri = resolve(r.res, refPath + ".res");
					if (ri < 0) { return; }
					const ResourceInfo info = m_out.resources[static_cast<size_t>(ri)];
					const ResourceDesc* rd  = descOf(static_cast<uint32_t>(ri));
					const bool isBuffer  = rd && rd->kind == ResourceKind::Buffer;
					const bool isTexture = rd && rd->kind == ResourceKind::Texture;

					// 入力 / 出力に置ける使い方か
					if (!output && !isInputAccess(r.as)) {
						error(refPath + ".as", gfxText(GfxMsg::WriteInOutputs, nameOf(r.as)));
						return;
					}
					if (output && !isOutputAccess(r.as)) {
						error(refPath + ".as", gfxText(GfxMsg::WriteInInputs, nameOf(r.as)));
						return;
					}
					if (info.isPrev() && (output || (r.as != Access::SRV && r.as != Access::CopySrc))) {
						error(refPath + ".res", gfxText(GfxMsg::PrevReadOnly));
						return;
					}
					// パスの種類と使い方
					if (p.type == PassType::Copy && !isCopyAccess(r.as)) {
						error(refPath + ".as", gfxText(GfxMsg::CopyAccessOnly));
						return;
					}
					if (p.type != PassType::Copy && isCopyAccess(r.as)) {
						error(refPath + ".as", gfxText(GfxMsg::CopyPassOnly, nameOf(r.as)));
						return;
					}
					if (p.type == PassType::Compute && (r.as == Access::RTV || r.as == Access::DSV || r.as == Access::DSVRead)) {
						error(refPath + ".as", gfxText(GfxMsg::ComputeNoTargets));
						return;
					}
					// リソースの種類とフォーマット
					if (isBuffer && (r.as == Access::RTV || r.as == Access::DSV || r.as == Access::DSVRead || r.as == Access::ResolveSrc || r.as == Access::ResolveDst)) {
						error(refPath + ".as", gfxText(GfxMsg::BufferNotUsable, refName(r)));
					}
					if (isTexture && r.as == Access::IndirectArgs) {
						error(refPath + ".as", gfxText(GfxMsg::IndirectNeedsBuffer));
					}
					if (isTexture && r.as == Access::RTV && isDepthFormat(rd->format)) {
						error(refPath + ".as", gfxText(GfxMsg::DepthNotRtv));
					}
					if (isTexture && (r.as == Access::DSV || r.as == Access::DSVRead) && !isDepthFormat(rd->format)) {
						error(refPath + ".as", gfxText(GfxMsg::DsvNeedsDepth));
					}
					if (isTexture && (r.as == Access::RTV || r.as == Access::DSV) && rd->dimension == TextureDimension::Tex3D) {
						error(refPath + ".as", gfxText(GfxMsg::Tex3DNoTargets));
					}
					if (isTexture && r.as == Access::ResolveSrc && rd->sampleCount < 2) {
						error(refPath + ".as", gfxText(GfxMsg::ResolveSrcMsaa));
					}
					if (isTexture && r.as == Access::ResolveDst && rd->sampleCount != 1) {
						error(refPath + ".as", gfxText(GfxMsg::ResolveDstNoMsaa));
					}
					if (r.as == Access::RTV) {
						hasTarget = true;
						if (r.rtvIndex >= GFX_MAX_RENDER_TARGETS) {
							error(refPath + ".as", gfxText(GfxMsg::RtvNumber));
						} else if (!rtvIndices.insert(r.rtvIndex).second) {
							error(refPath + ".as", gfxText(GfxMsg::Overlaps, refName(r)));
						}
					}
					if (r.as == Access::DSV) {
						hasTarget = true;
						if (hasDSV) { error(refPath + ".as", gfxText(GfxMsg::OneDsv)); }
						hasDSV = true;
					}
					// load
					if (output && r.load == LoadOp::Clear && r.as != Access::RTV && r.as != Access::DSV) {
						error(refPath + ".load", gfxText(GfxMsg::ClearTargetsOnly));
					}
					if (output && r.load == LoadOp::Auto) {   // RTV / DSV の auto は resolveAutoLoad で決まっている
						error(refPath + ".load", gfxText(GfxMsg::AutoTargetsOnly));
					}

					// bind
					if (needsBind(p.type, r.as)) {
						if (!r.bind.valid()) {
							error(refPath + ".bind", gfxText(GfxMsg::BindMissingHelp));
						}
					} else if (r.bind.valid()) {
						warning(refPath + ".bind", gfxText(GfxMsg::BindIgnored, refName(r)));
					}

					// サブリソースの範囲
					Range rg;
					if (!rangeOf(r, info, rd, refPath, rg)) {
						return;
					}

					// 読み書きの記録 (サブリソースごと)
					const bool write = output;
					const bool read  = !output || (r.load == LoadOp::Load && r.as != Access::CopyDst && r.as != Access::ResolveDst);
					const bool uav   = r.as == Access::UAV;
					const GfxResourceState st = requiredState(p.type, r.as);
					auto& subs = uses[static_cast<uint32_t>(ri)];
					for (uint32_t s = rg.s0; s < rg.s0 + rg.sc; ++s) {
						for (uint32_t m = rg.m0; m < rg.m0 + rg.mc; ++m) {
							const uint32_t sub = m + s * info.mips;
							SubUse& u = subs[sub];
							if (!u.first.empty()) {
								// 同じサブリソースを同じパスで 2 回使う: UAV を入力と出力に書いた場合だけ許す
								const bool bothUav = u.uav && uav && (u.write != write);
								if (!bothUav && (write || u.write || u.uav != uav)) {
									error(refPath, gfxText(GfxMsg::SubresourceConflict, r.res, m, s, u.first, refName(r)));
									return;
								}
								u.state = write ? st : (u.write ? u.state : (u.state | st));
							} else {
								u.first = refName(r);
								u.path  = refPath;
								u.state = st;
							}
							u.uav   = u.uav || uav;
							u.read  = u.read || read;
							u.write = u.write || write;
						}
					}
					if (write && info.imported()) {
						m_roots.insert(ei);
					}
				};

				for (size_t i = 0; i < p.inputs.size(); ++i) {
					use(p.inputs[i], path + ".inputs[" + std::to_string(i) + "]", false);
				}
				for (size_t i = 0; i < p.outputs.size(); ++i) {
					use(p.outputs[i], path + ".outputs[" + std::to_string(i) + "]", true);
				}

				if (p.type == PassType::Raster && !hasTarget) {
					error(path + ".outputs", gfxText(GfxMsg::RasterNeedsTarget));
				}
				if (p.keep) {
					m_roots.insert(ei);
				}

				// ---- 定数 ----
				for (size_t i = 0; i < p.constants.size(); ++i) {
					const ConstantRef& c  = p.constants[i];
					const std::string  cp = path + ".constants[" + std::to_string(i) + "]";
					if (p.type == PassType::Copy) { warning(cp, gfxText(GfxMsg::CopyNoConstants)); continue; }
					if (c.source.empty()) {
						error(cp + ".source", gfxText(GfxMsg::ConstantNoSource));
					}
					if (!c.bind.valid())  { error(cp + ".bind", gfxText(GfxMsg::BindMissing)); }
					if (c.source == "inline" && c.values.empty()) {
						error(cp + ".values", gfxText(GfxMsg::InlineNeedsValues));
					}
					if (c.source != "inline" && !c.values.empty()) {
						warning(cp + ".values", gfxText(GfxMsg::ValuesNotUsed));
					}
				}

				validateBindings(ei);
			}

			// ---- bind: 重なりと、バインディングレイアウトとの照合 ----
			void validateBindings(uint32_t ei)
			{
				const PassDesc&    p    = m_passes[ei].d;
				const std::string& path = m_passes[ei].path;
				if (p.type == PassType::Copy) {
					return;
				}

				struct Item { Binding bind; std::string path; GfxDescriptorRangeType kind; bool constant; const ConstantRef* c; bool texture; std::string res; };
				std::vector<Item> items;
				auto addRef = [&](const std::vector<PassResourceRef>& refs, const char* key) {
					for (size_t i = 0; i < refs.size(); ++i) {
						const PassResourceRef& r = refs[i];
						if (!needsBind(p.type, r.as) || !r.bind.valid()) {
							continue;
						}
						const auto it = m_resIndex.find(r.res);
						const ResourceDesc* rd = it != m_resIndex.end() ? descOf(it->second) : nullptr;
						items.push_back({ r.bind, path + "." + key + "[" + std::to_string(i) + "].bind",
						                  r.as == Access::UAV ? GfxDescriptorRangeType::UAV : GfxDescriptorRangeType::SRV,
						                  false, nullptr, !rd || rd->kind != ResourceKind::Buffer, r.res });
					}
				};
				addRef(p.inputs, "inputs");
				addRef(p.outputs, "outputs");
				for (size_t i = 0; i < p.constants.size(); ++i) {
					if (p.constants[i].bind.valid()) {
						items.push_back({ p.constants[i].bind, path + ".constants[" + std::to_string(i) + "].bind",
						                  GfxDescriptorRangeType::CBV, true, &p.constants[i], false, {} });
					}
				}

				// 同じ場所に 2 つつないでいないか (同じ UAV を入力と出力に書いて読み書きする場合は、同じ場所でよい)
				std::map<std::pair<int32_t, uint32_t>, const Item*> seen;
				for (const auto& it : items) {
					const auto key = std::make_pair(it.bind.param, it.bind.offset);
					auto [pos, inserted] = seen.emplace(key, &it);
					if (inserted) {
						continue;
					}
					const Item& first = *pos->second;
					const bool sameUav = !it.constant && !first.constant && it.kind == GfxDescriptorRangeType::UAV
					                  && first.kind == GfxDescriptorRangeType::UAV && it.res == first.res;
					if (!sameUav) {
						error(it.path, gfxText(GfxMsg::BindOverlap, it.bind.param, it.bind.offset, first.path));
					}
				}

				// バインディングレイアウトとの照合
				if (!m_opt.bindingLayout || p.pipeline.empty() || items.empty()) {
					return;
				}
				const GfxBindingLayoutDesc* layout = m_opt.bindingLayout(p.pipeline);
				if (!layout) {
					warning(path + ".pipeline", gfxText(GfxMsg::BindNotChecked));
					return;
				}
				for (const auto& it : items) {
					const uint32_t param = static_cast<uint32_t>(it.bind.param);
					if (param >= layout->numParameters || param >= GFX_MAX_ROOT_PARAMETERS) {
						error(it.path, gfxText(GfxMsg::ParamMissing, param, layout->numParameters));
						continue;
					}
					const GfxRootParameter& rp = layout->parameters[param];
					const char* want = rangeTypeName(it.kind);
					switch (rp.parameterType) {
					case GfxRootParameterType::DescriptorTable:
					{
						GfxDescriptorRangeType t = GfxDescriptorRangeType::SRV;
						uint64_t size = 0;
						if (!tableTypeAt(*layout, rp, it.bind.offset, t, size)) {
							error(it.path, gfxText(GfxMsg::OffsetOutsideTable, it.bind.offset, param, size));
						} else if (t != it.kind) {
							error(it.path, gfxText(GfxMsg::TableTypeMismatch, param, it.bind.offset, rangeTypeName(t), want));
						}
						break;
					}
					case GfxRootParameterType::Constants32Bit:
						if (!it.constant) {
							error(it.path, gfxText(GfxMsg::ParamIsConstants, param, want));
						} else if (it.c && it.c->source != "inline") {
							error(it.path, gfxText(GfxMsg::RootConstantInlineOnly));
						} else if (it.c && it.bind.offset + it.c->values.size() > rp.num32BitValues) {
							error(it.path, gfxText(GfxMsg::RootConstantTooMany, it.c->values.size(), rp.num32BitValues, it.bind.offset));
						}
						break;
					case GfxRootParameterType::CBV:
					case GfxRootParameterType::SRV:
					case GfxRootParameterType::UAV:
					{
						const GfxDescriptorRangeType t = rp.parameterType == GfxRootParameterType::CBV ? GfxDescriptorRangeType::CBV
						                               : rp.parameterType == GfxRootParameterType::SRV ? GfxDescriptorRangeType::SRV
						                               :                                                  GfxDescriptorRangeType::UAV;
						if (t != it.kind) {
							error(it.path, gfxText(GfxMsg::RootTypeMismatch, param, rangeTypeName(t), want));
						} else if (!it.constant && it.texture) {
							error(it.path, gfxText(GfxMsg::RootBufferOnly));
						}
						if (it.bind.offset != 0) {
							warning(it.path, gfxText(GfxMsg::RootNoOffset));
						}
						break;
					}
					}
				}
			}

			// ---- 4. 依存 ----
			void addEdge(uint32_t from, uint32_t to, bool raw)
			{
				if (from == to) { return; }
				m_succ[from].insert(to);
				m_pred[to].insert(from);
				if (raw) { m_rawPred[to].insert(from); }
			}

			void buildDependencies()
			{
				// サブリソースごとに、宣言順でたどる
				std::set<std::pair<uint32_t, uint32_t>> reported;   // (パス, リソース): 同じ間違いを 1 回だけ出す
				for (uint32_t ri = 0; ri < m_out.resources.size(); ++ri) {
					const ResourceInfo& info = m_out.resources[ri];
					if (info.isPrev()) {
						continue;   // 前フレームの内容は、このフレームのパスに依存しない
					}
					std::map<uint32_t, int32_t> lastWriter;
					std::map<uint32_t, std::vector<uint32_t>> readers;
					for (uint32_t ei = 0; ei < m_passes.size(); ++ei) {
						auto it = m_uses[ei].find(ri);
						if (it == m_uses[ei].end()) {
							continue;
						}
						for (const auto& [sub, u] : it->second) {
							auto lw = lastWriter.find(sub);
							const int32_t writer = lw != lastWriter.end() ? lw->second : -1;
							if (u.read) {
								if (writer >= 0) {
									addEdge(static_cast<uint32_t>(writer), ei, true);
								} else if (!info.imported() && reported.insert({ ei, ri }).second) {
									const std::string where = info.mips * info.layers > 1
										? gfxText(GfxMsg::SubresourceAt, sub % info.mips, sub / info.mips) : "";
									if (u.write) {
										warning(u.path + ".load", gfxText(GfxMsg::LoadUndefined, info.name, where));
									} else {
										error(u.path, gfxText(GfxMsg::ReadBeforeWrite, info.name, where, m_passes[ei].name));
									}
								}
							}
							if (u.write) {
								for (uint32_t r : readers[sub]) {
									addEdge(r, ei, false);
								}
								if (writer >= 0) {
									addEdge(static_cast<uint32_t>(writer), ei, false);
								}
								lastWriter[sub] = static_cast<int32_t>(ei);
								readers[sub].clear();
							} else {
								readers[sub].push_back(ei);
							}
						}
					}
					m_lastWriters[ri] = lastWriter;
				}

				// 明示的な依存 (after)。元の名前を書くと、すべての繰り返しのあとになる
				for (uint32_t ei = 0; ei < m_passes.size(); ++ei) {
					const PassDesc& p = m_passes[ei].d;
					for (size_t i = 0; i < p.after.size(); ++i) {
						const std::string ap = m_passes[ei].path + ".after[" + std::to_string(i) + "]";
						std::vector<uint32_t> targets;
						if (auto it = m_passByName.find(p.after[i]); it != m_passByName.end()) {
							targets.push_back(it->second);
						} else if (auto bt = m_byBase.find(p.after[i]); bt != m_byBase.end()) {
							targets = bt->second;
						} else if (m_baseNames.count(p.after[i])) {
							warning(ap, gfxText(GfxMsg::AfterDisabled, p.after[i]));
							continue;
						} else {
							error(ap, gfxText(GfxMsg::PassMissing, p.after[i]));
							continue;
						}
						for (uint32_t t : targets) {
							if (t == ei) { error(ap, gfxText(GfxMsg::AfterItself)); continue; }
							addEdge(t, ei, false);
						}
					}
				}
			}

			// ---- 5. カリング ----
			void cull()
			{
				std::vector<uint32_t> stack(m_roots.begin(), m_roots.end());
				bool changed = true;
				while (changed) {
					changed = false;
					while (!stack.empty()) {
						const uint32_t e = stack.back();
						stack.pop_back();
						if (!m_needed.insert(e).second) {
							continue;
						}
						for (uint32_t q : m_rawPred[e]) {
							stack.push_back(q);
						}
					}
					// 残るパスが name@prev を読むなら、次のフレームのために name を最後に書くパスも残す
					for (uint32_t e : std::vector<uint32_t>(m_needed.begin(), m_needed.end())) {
						for (const auto& [ri, subs] : m_uses[e]) {
							const int32_t base = m_out.resources[ri].historyOf;
							if (base < 0) { continue; }
							for (const auto& [sub, w] : m_lastWriters[static_cast<uint32_t>(base)]) {
								if (!m_needed.count(static_cast<uint32_t>(w))) {
									stack.push_back(static_cast<uint32_t>(w));
									changed = true;
								}
							}
						}
					}
				}
				for (uint32_t e = 0; e < m_passes.size(); ++e) {
					if (!m_needed.count(e)) {
						m_out.skipped.push_back({ m_passes[e].name, m_passes[e].descIndex, SkippedPass::Reason::Culled });
					}
				}
				if (m_roots.empty() && !m_passes.empty()) {
					warning("passes", gfxText(GfxMsg::NoResult));
				}
			}

			// ---- 6. 順序 (トポロジカルソート) ----
			bool sortPasses()
			{
				std::map<uint32_t, uint32_t> indegree;
				for (uint32_t e : m_needed) {
					uint32_t n = 0;
					for (uint32_t q : m_pred[e]) {
						if (m_needed.count(q)) { ++n; }
					}
					indegree[e] = n;
				}
				// order の小さい順、同じなら宣言順 (展開した順)
				auto later = [this](uint32_t a, uint32_t b) {
					const int32_t oa = m_passes[a].d.order, ob = m_passes[b].d.order;
					return oa != ob ? oa > ob : a > b;
				};
				std::priority_queue<uint32_t, std::vector<uint32_t>, decltype(later)> ready(later);
				for (const auto& [e, n] : indegree) {
					if (n == 0) { ready.push(e); }
				}

				while (!ready.empty()) {
					const uint32_t e = ready.top();
					ready.pop();
					m_sorted.push_back(e);
					for (uint32_t q : m_succ[e]) {
						auto it = indegree.find(q);
						if (it != indegree.end() && --it->second == 0) {
							ready.push(q);
						}
					}
				}
				if (m_sorted.size() != m_needed.size()) {
					std::string names;
					for (const auto& [e, n] : indegree) {
						if (n > 0) {
							names += (names.empty() ? "" : ", ") + m_passes[e].name;
						}
					}
					error("passes", gfxText(GfxMsg::PassCycle, names));
					return false;
				}
				return true;
			}

			// ---- 7. 寿命とバリア ----
			void simulate()
			{
				struct Track
				{
					bool                          started  = false;
					std::vector<GfxResourceState> states;           // サブリソースごと
					bool                          uavWrite = false;  // 直前に使ったパスが UAV で書いた
				};
				std::vector<Track> track(m_out.resources.size());

				for (size_t k = 0; k < m_sorted.size(); ++k) {
					const uint32_t ei = m_sorted[k];
					CompiledPass cp;
					cp.passIndex = m_passes[ei].descIndex;
					cp.name      = m_passes[ei].name;
					cp.iteration = m_passes[ei].iteration;
					cp.desc      = m_passes[ei].d;

					for (const auto& [ri, subs] : m_uses[ei]) {
						ResourceInfo& info = m_out.resources[ri];
						Track&        t    = track[ri];
						const uint32_t total = info.mips * info.layers;
						if (info.firstPass < 0) { info.firstPass = static_cast<int32_t>(k); }
						info.lastPass = static_cast<int32_t>(k);

						bool anyWrite = false, anyUav = false, uavWriteNow = false;
						for (const auto& [sub, u] : subs) {
							anyWrite    |= u.write;
							anyUav      |= u.state == GfxResourceState::UnorderedAccess;
							uavWriteNow |= u.uav && u.write;
						}
						if (anyWrite) { info.written = true; }

						// 最初に使うとき
						const bool trackedStart = info.imported() || info.isPrev()
						                       || (descOf(static_cast<uint32_t>(ri)) && descOf(static_cast<uint32_t>(ri))->history);
						if (!t.started) {
							t.started = true;
							const GfxResourceState first = subs.begin()->second.state;
							t.states.assign(total, first);
							if (trackedStart) {
								// インポートと履歴は、エンジンの状態追跡の値から遷移する (サブリソースは 1 つ)
								cp.barriers.push_back({ ri, GfxBarrierType::Transition, GfxResourceState::Tracked, first, GFX_ALL_SUBRESOURCES });
							} else {
								info.initialState = first;   // 一時リソースは、最初に使う状態で作る
							}
						} else if (anyUav && t.uavWrite) {
							// 前のパスが UAV で書いたものを、続けて UAV で使う
							bool allUav = true;
							for (const auto& [sub, u] : subs) {
								allUav &= (u.state == GfxResourceState::UnorderedAccess && t.states[sub] == GfxResourceState::UnorderedAccess);
							}
							if (allUav) {
								cp.barriers.push_back({ ri, GfxBarrierType::UAV, GfxResourceState::UnorderedAccess, GfxResourceState::UnorderedAccess, GFX_ALL_SUBRESOURCES });
							}
						}

						// 状態遷移: すべてのサブリソースを同じ状態から同じ状態にするなら 1 つにまとめる
						bool uniformBefore = true, uniformAfter = true;
						const GfxResourceState b0 = t.states[subs.begin()->first];
						const GfxResourceState a0 = subs.begin()->second.state;
						for (const auto& [sub, u] : subs) {
							uniformBefore &= t.states[sub] == b0;
							uniformAfter  &= u.state == a0;
						}
						bool restUniform = true;
						for (uint32_t s = 0; s < total; ++s) {
							restUniform &= t.states[s] == b0;
						}
						if (subs.size() == total && uniformBefore && uniformAfter && restUniform) {
							if (b0 != a0) {
								cp.barriers.push_back({ ri, GfxBarrierType::Transition, b0, a0, GFX_ALL_SUBRESOURCES });
							}
						} else {
							for (const auto& [sub, u] : subs) {
								if (t.states[sub] != u.state) {
									cp.barriers.push_back({ ri, GfxBarrierType::Transition, t.states[sub], u.state, sub });
								}
							}
						}
						for (const auto& [sub, u] : subs) {
							t.states[sub] = u.state;
						}
						t.uavWrite = uavWriteNow;
					}
					m_out.passes.push_back(std::move(cp));
				}

				for (size_t ri = 0; ri < m_out.resources.size(); ++ri) {
					ResourceInfo& info = m_out.resources[ri];
					const Track&  t    = track[ri];
					if (!t.states.empty()) {
						info.finalState   = t.states[0];
						info.finalUniform = std::all_of(t.states.begin(), t.states.end(), [&](GfxResourceState s) { return s == t.states[0]; });
					}
					const bool generated = info.descIndex >= static_cast<int32_t>(m_g.resources.size());
					if (!info.used() && info.descIndex >= 0 && !info.isPrev() && !generated) {
						warning("resources." + info.name, gfxText(GfxMsg::ResourceUnused));
					}
					if (info.isPrev() && info.used()) {
						const ResourceInfo& base = m_out.resources[static_cast<size_t>(info.historyOf)];
						if (!base.written) {
							warning("resources." + base.name, gfxText(GfxMsg::PrevNeverWritten, info.name, base.name));
						}
					}
				}
			}

			CompiledGraph finish()
			{
				m_out.ok = m_out.errors().empty();
				return std::move(m_out);
			}

			const GraphDesc&      m_g;
			const CompileOptions& m_opt;
			CompiledGraph         m_out;

			std::map<std::string, Parameter>                    m_params;
			std::unordered_map<std::string, uint32_t>           m_resIndex;
			std::map<std::pair<size_t, size_t>, std::string>    m_portRes;      // (パス, 出力の位置) → 未接続の出力のテクスチャ
			std::vector<ExpPass>                                m_passes;       // 展開したパス (宣言順)
			std::unordered_map<std::string, uint32_t>           m_passByName;   // 展開した名前 → m_passes の位置
			std::unordered_map<std::string, std::vector<uint32_t>> m_byBase;    // 元の名前 → 展開したパス
			std::set<std::string>                               m_baseNames;    // 宣言されたすべてのパスの名前
			std::vector<std::map<uint32_t, std::map<uint32_t, SubUse>>> m_uses; // パス → リソース → サブリソース → 使い方
			std::map<uint32_t, std::map<uint32_t, int32_t>>     m_lastWriters;  // リソース → サブリソース → 最後に書くパス
			std::map<uint32_t, std::set<uint32_t>>              m_succ, m_pred, m_rawPred;
			std::set<uint32_t>                                  m_roots, m_needed;
			std::vector<uint32_t>                               m_sorted;
		};
	} // namespace

	CompiledGraph compile(const GraphDesc& graph, const CompileOptions& options)
	{
		return Compiler(graph, options).run();
	}
} // namespace Gfx::Rg
