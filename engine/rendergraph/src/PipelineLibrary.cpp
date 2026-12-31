// ============================================================
//  engine/rendergraph/src/PipelineLibrary.cpp
// ============================================================
#include "gfx/rendergraph/PipelineLibrary.h"
#include "gfx/rendergraph/GraphAsset.h"   // readTextFile / writeTextFileAtomic / pathFromUtf8

#include <algorithm>
#include <cctype>

#include <fstream>
#include <sstream>

namespace Gfx::Rg
{
	// ============================================================
	//  JSON との相互変換
	// ============================================================
	namespace
	{
		// gfxFromJson の診断に、親のパスを付けて移す
		void moveDiagnostics(GfxJsonDiagnostics& from, const std::string& prefix, GfxJsonDiagnostics& to)
		{
			for (auto& e : from.errors)   { to.errors.push_back(prefix + "." + e); }
			for (auto& w : from.warnings) { to.warnings.push_back(prefix + "." + w); }
		}

		bool readStage(const GfxJson& v, const std::string& path, ShaderStageAsset& out, GfxJsonDiagnostics& d)
		{
			if (!v.isObject()) { d.errors.push_back(path + ": " + gfxText(GfxMsg::NeedFileObject)); return false; }
			bool ok = true;
			for (size_t i = 0; i < v.keys().size(); ++i) {
				const std::string& key = v.keys()[i];
				const GfxJson&     val = v.valueAt(i);
				const std::string  kp  = path + "." + key;
				if (key == "file" || key == "entry" || key == "profile") {
					if (!val.isString()) { d.errors.push_back(kp + ": " + gfxText(GfxMsg::NeedString)); ok = false; continue; }
					(key == "file" ? out.file : key == "entry" ? out.entry : out.profile) = val.asString();
				} else if (key == "defines") {
					if (!val.isObject()) {
						d.errors.push_back(kp + ": " + gfxText(GfxMsg::NeedValueMap));
						ok = false;
						continue;
					}
					for (size_t k = 0; k < val.keys().size(); ++k) {
						const GfxJson& dv = val.valueAt(k);
						std::string value;
						if (dv.isString())      {
							value = dv.asString();
						} else if (dv.isNumber()) {
							std::ostringstream s;
							s << dv.asNumber();
							value = s.str();
						} else if (dv.isBool())   {
							value = dv.asBool() ? "1" : "0";
						} else {
							d.errors.push_back(kp + "." + val.keys()[k] + ": " + gfxText(GfxMsg::NeedStringOrNumber));
							ok = false;
							continue;
						}
						out.defines.emplace_back(val.keys()[k], value);
					}
				} else {
					d.warnings.push_back(kp + ": " + gfxText(GfxMsg::UnknownKeyIgnored));
				}
			}
			if (out.file.empty()) { d.errors.push_back(path + ".file: " + gfxText(GfxMsg::ShaderFileUnset)); ok = false; }
			return ok;
		}

		GfxJson writeStage(const ShaderStageAsset& s)
		{
			GfxJson j = GfxJson::object();
			j.set("file", s.file);
			if (s.entry != "main") { j.set("entry", s.entry); }
			if (!s.profile.empty()) { j.set("profile", s.profile); }
			if (!s.defines.empty()) {
				GfxJson d = GfxJson::object();
				for (const auto& [name, value] : s.defines) { d.set(name, value); }
				j.set("defines", std::move(d));
			}
			return j;
		}
	} // namespace

	bool pipelineAssetFromJson(const GfxJson& json, PipelineAsset& out, GfxJsonDiagnostics* diag)
	{
		GfxJsonDiagnostics local;
		GfxJsonDiagnostics& d = diag ? *diag : local;
		const size_t errorsBefore = d.errors.size();
		if (!json.isObject()) {
			d.errors.push_back("(root): " + gfxText(GfxMsg::NeedObject));
			return false;
		}
		PipelineAsset a;
		for (size_t i = 0; i < json.keys().size(); ++i) {
			const std::string& key = json.keys()[i];
			const GfxJson&     v   = json.valueAt(i);
			if (key == "version") {
				if (!v.isNumber()) {
					d.errors.push_back("version: " + gfxText(GfxMsg::NeedNumber));
				} else if (v.asNumber() > 1) {
					d.warnings.push_back("version: " + gfxText(GfxMsg::AssetNewerVersion));
				}
			} else if (key == "type") {
				if (v.isString() && v.asString() == "graphics")     {
					a.compute = false;
				} else if (v.isString() && v.asString() == "compute") {
					a.compute = true;
				} else {
					d.errors.push_back("type: " + gfxText(GfxMsg::AssetTypeChoice));
				}
			} else if (key == "shaders" || key == "layout" || key == "state") {
				continue;   // type を読んでから
			} else {
				d.warnings.push_back(key + ": " + gfxText(GfxMsg::UnknownKeyIgnored));
			}
		}

		if (const GfxJson* shaders = json.find("shaders")) {
			if (!shaders->isObject()) {
				d.errors.push_back("shaders: " + gfxText(GfxMsg::NeedObject));
			} else {
				for (size_t i = 0; i < shaders->keys().size(); ++i) {
					const std::string& stage = shaders->keys()[i];
					const std::string  sp    = "shaders." + stage;
					ShaderStageAsset* target = nullptr;
					if (!a.compute && stage == "vs") {
						target = &a.vs;
					} else if (!a.compute && stage == "ps") {
						target = &a.ps;
					} else if (a.compute && stage == "cs") {
						target = &a.cs;
					} else {
						d.errors.push_back(sp + ": " + (a.compute ? gfxText(GfxMsg::ComputeStages) : gfxText(GfxMsg::GraphicsStages)));
						continue;
					}
					readStage(shaders->valueAt(i), sp, *target, d);
				}
			}
		}
		if (a.compute ? !a.cs.used() : !a.vs.used()) {
			d.errors.push_back(a.compute ? "shaders.cs: " + gfxText(GfxMsg::NoComputeShader) : "shaders.vs: " + gfxText(GfxMsg::NoVertexShader));
		}

		if (const GfxJson* layout = json.find("layout")) {
			GfxJsonDiagnostics ld;
			gfxFromJson(*layout, a.layout, &ld);
			moveDiagnostics(ld, "layout", d);
		}
		if (const GfxJson* state = json.find("state")) {
			if (a.compute) {
				d.warnings.push_back("state: " + gfxText(GfxMsg::ComputeIgnores));
			} else {
				GfxJsonDiagnostics sd;
				gfxFromJson(*state, a.state, &sd);
				moveDiagnostics(sd, "state", d);
			}
		}
		if (d.errors.size() != errorsBefore) {
			return false;
		}
		out = std::move(a);
		return true;
	}

	GfxJson pipelineAssetToJson(const PipelineAsset& a)
	{
		GfxJson j = GfxJson::object();
		j.set("version", 1);
		j.set("type", a.compute ? "compute" : "graphics");
		GfxJson shaders = GfxJson::object();
		if (a.compute) {
			shaders.set("cs", writeStage(a.cs));
		} else {
			shaders.set("vs", writeStage(a.vs));
			if (a.ps.used()) { shaders.set("ps", writeStage(a.ps)); }
		}
		j.set("shaders", std::move(shaders));
		j.set("layout", gfxToJson(a.layout));
		if (!a.compute) {
			// 出力のフォーマットはパスから決めるので書かない
			GfxGraphicsPipelineDesc s = a.state;
			s.numRenderTargets = 0;
			for (auto& f : s.rtvFormats) { f = GfxFormat::Unknown; }
			s.dsvFormat   = GfxFormat::Unknown;
			s.sampleCount = 1;
			j.set("state", gfxToJson(s));
		}
		return j;
	}

	// ============================================================
	//  PipelineLibrary
	// ============================================================
	namespace
	{
		std::string layoutKey(const GfxBindingLayoutDesc& d)
		{
			return gfxJsonStringify(gfxToJson(d), 0);
		}
	} // namespace

	PipelineLibrary::PipelineLibrary(GraphicsEngine& engine, ShaderLibrary& shaders)
		: m_engine(engine), m_shaders(shaders)
	{
	}

	PipelineLibrary::~PipelineLibrary()
	{
		clear();
	}

	void PipelineLibrary::setRoot(const std::filesystem::path& root)
	{
		m_root = root;
		m_shaders.addSearchPath(root);
	}

	void PipelineLibrary::error(const std::string& text)
	{
		m_errors.push_back(text);
	}

	bool PipelineLibrary::readAsset(Entry& e, PipelineAsset& out)
	{
		std::string text;
		if (!readTextFile(e.watch.path(), text)) {
			error(e.path + ": " + gfxText(GfxMsg::PipelineUnreadable));
			return false;
		}
		GfxJson json;
		std::string parseError;
		if (!gfxJsonParse(text, json, &parseError)) {
			error(e.path + ": JSON: " + parseError);
			return false;
		}
		GfxJsonDiagnostics diag;
		const bool ok = pipelineAssetFromJson(json, out, &diag);
		for (const auto& s : diag.errors)   { error(e.path + ": " + s); }
		for (const auto& s : diag.warnings) { error(e.path + ": " + gfxText(GfxMsg::WarningOf, s)); }
		return ok;
	}

	PipelineLibrary::Entry* PipelineLibrary::entry(const std::string& path)
	{
		for (auto& e : m_entries) {
			if (e->path == path) {
				return e.get();
			}
		}

		auto e = std::make_unique<Entry>();
		e->path      = path;
		e->debugName = path;
		e->loaded    = true;
		e->watch     = FileWatch(m_root / pathFromUtf8(path));
		e->ok        = readAsset(*e, e->asset);
		m_entries.push_back(std::move(e));
		return m_entries.back().get();
	}

	const PipelineAsset* PipelineLibrary::asset(const std::string& path)
	{
		Entry* e = entry(path);
		return e->ok ? &e->asset : nullptr;
	}

	const GfxBindingLayoutDesc* PipelineLibrary::bindingLayout(const std::string& path)
	{
		const PipelineAsset* a = asset(path);
		return a ? &a->layout : nullptr;
	}

	BindingLayoutHandle PipelineLibrary::layoutHandle(const std::string& path)
	{
		Entry* e = entry(path);
		if (!e->ok || e->layoutFailed) {
			return {};
		}
		if (!e->layout.valid()) {
			GfxBindingLayoutDesc d = e->asset.layout;
			d.debugName = e->debugName.c_str();
			e->layout   = m_engine.createBindingLayout(d);
			if (!e->layout.valid()) {
				e->layoutFailed = true;
				error(path + ": " + gfxText(GfxMsg::LayoutFailed));
			}
		}
		return e->layout;
	}

	ShaderHandle PipelineLibrary::loadShader(Entry& e, const ShaderStageAsset& s, ShaderStage stage, const char* key)
	{
		ShaderLibrary::Options o;
		o.entryPoint = s.entry;
		o.profile    = s.profile;
		o.defines    = s.defines;
		const ShaderHandle h = m_shaders.load(pathFromUtf8(s.file), stage, o);
		if (!h.valid()) {
			error(e.path + ": shaders." + key + ": " + m_shaders.lastError());
		}
		return h;
	}

	namespace
	{
		bool sameSemantic(const char* a, uint32_t ai, const char* b, uint32_t bi)
		{
			if (ai != bi) {
				return false;
			}
			for (; *a && *b; ++a, ++b) {
				if (std::tolower(static_cast<unsigned char>(*a)) != std::tolower(static_cast<unsigned char>(*b))) {
					return false;
				}
			}
			return *a == *b;
		}

		// パイプラインを作れなかったときに、よくある原因 (シグネチャのずれ) をリフレクションで探して文にする。見つからなければ空
		//   ・VS が読む要素が、入力レイアウトにない (例: VS に TEXCOORD0 を足したが、パイプラインの inputLayout にない)
		//   ・PS が読む要素が、VS の出力にない
		std::string explainGraphicsFailure(GraphicsEngine& engine, const GfxGraphicsPipelineDesc& d)
		{
			auto vsRef = std::make_unique<GfxShaderReflection>();
			auto psRef = std::make_unique<GfxShaderReflection>();
			const bool hasVs = d.vs.valid() && engine.getShaderReflection(d.vs, *vsRef);
			const bool hasPs = d.ps.valid() && engine.getShaderReflection(d.ps, *psRef);
			std::string out;
			auto add = [&](const std::string& s) { out += (out.empty() ? "" : " / ") + s; };
			if (hasVs) {
				for (uint32_t i = 0; i < vsRef->inputCount; ++i) {
					const GfxShaderSignatureParam& p = vsRef->inputs[i];
					if (p.systemValue != GfxSystemValue::Undefined) {
						continue;   // SV_VertexID など
					}
					bool found = false;
					for (uint32_t k = 0; k < d.inputLayout.elementCount && !found; ++k) {
						found = sameSemantic(p.semanticName, p.semanticIndex, d.inputLayout.elements[k].semanticName, d.inputLayout.elements[k].semanticIndex);
					}
					if (!found) {
						add(gfxText(GfxMsg::VsInputMissing, p.semanticName, p.semanticIndex));
					}
				}
			}
			if (hasVs && hasPs) {
				for (uint32_t i = 0; i < psRef->inputCount; ++i) {
					const GfxShaderSignatureParam& p = psRef->inputs[i];
					if (p.systemValue != GfxSystemValue::Undefined && p.systemValue != GfxSystemValue::Position) {
						continue;   // SV_IsFrontFace など、ラスタライザーが作るもの
					}
					bool found = false;
					for (uint32_t k = 0; k < vsRef->outputCount && !found; ++k) {
						found = sameSemantic(p.semanticName, p.semanticIndex, vsRef->outputs[k].semanticName, vsRef->outputs[k].semanticIndex);
					}
					if (!found) {
						add(gfxText(GfxMsg::PsInputMissing, p.semanticName, p.semanticIndex));
					}
				}
			}
			return out;
		}
	} // namespace

	PipelineHandle PipelineLibrary::graphics(const std::string& path, const PipelineTargets& targets)
	{
		Entry* e = entry(path);
		if (!e->ok) {
			return {};
		}
		for (const auto& v : e->variants) {
			if (!v.computeVariant && v.targets == targets) {
				return v.handle;
			}
		}

		Variant v;
		v.targets = targets;
		if (e->asset.compute) {
			error(path + ": " + gfxText(GfxMsg::ComputeInRaster));
		} else {
			const BindingLayoutHandle layout = layoutHandle(path);
			const ShaderHandle vs = loadShader(*e, e->asset.vs, ShaderStage::Vertex, "vs");
			const ShaderHandle ps = e->asset.ps.used() ? loadShader(*e, e->asset.ps, ShaderStage::Fragment, "ps") : ShaderHandle{};
			if (layout.valid() && vs.valid() && (ps.valid() || !e->asset.ps.used())) {
				GfxGraphicsPipelineDesc d = e->asset.state;
				d.bindingLayout    = layout;
				d.vs               = vs;
				d.ps               = ps;
				d.numRenderTargets = targets.numRenderTargets;
				for (uint32_t i = 0; i < GFX_MAX_RENDER_TARGETS; ++i) {
					d.rtvFormats[i] = i < targets.numRenderTargets ? targets.rtvFormats[i] : GfxFormat::Unknown;
				}
				d.dsvFormat   = targets.dsvFormat;
				d.sampleCount = targets.sampleCount;
				d.debugName   = e->debugName.c_str();
				v.handle = m_engine.createPipeline(d);
				if (!v.handle.valid()) {
					const std::string why = explainGraphicsFailure(m_engine, d);
					error(path + ": " + gfxText(GfxMsg::PipelineFailed, (why.empty() ? gfxText(GfxMsg::SeeDebug) : why)));
				}
			}
		}
		v.failed = !v.handle.valid();
		e->variants.push_back(v);
		return v.handle;
	}

	PipelineHandle PipelineLibrary::compute(const std::string& path)
	{
		Entry* e = entry(path);
		if (!e->ok) {
			return {};
		}
		for (const auto& v : e->variants) {
			if (v.computeVariant) {
				return v.handle;
			}
		}

		Variant v;
		v.computeVariant = true;
		if (!e->asset.compute) {
			error(path + ": " + gfxText(GfxMsg::GraphicsInCompute));
		} else {
			const BindingLayoutHandle layout = layoutHandle(path);
			const ShaderHandle cs = loadShader(*e, e->asset.cs, ShaderStage::Compute, "cs");
			if (layout.valid() && cs.valid()) {
				GfxComputePipelineDesc d;
				d.bindingLayout = layout;
				d.cs            = cs;
				d.debugName     = e->debugName.c_str();
				v.handle = m_engine.createPipeline(d);
				if (!v.handle.valid()) {
					error(path + ": " + gfxText(GfxMsg::PipelineFailedDebug));
				}
			}
		}
		v.failed = !v.handle.valid();
		e->variants.push_back(v);
		return v.handle;
	}

	// ============================================================
	//  変更の反映
	// ============================================================
	// 作ったパイプラインを、ハンドルのまま新しいアセットで作り直す。1 つでも作れなければ、すべて元に戻して false
	bool PipelineLibrary::apply(Entry& e, const PipelineAsset& next)
	{
		// まだ GPU のオブジェクトがない (前の読み込みが失敗していた、または使われていない)
		const bool anyCreated = e.layout.valid() || std::any_of(e.variants.begin(), e.variants.end(), [](const Variant& v) { return v.handle.valid(); });
		if (!e.ok || !anyCreated) {
			for (auto& v : e.variants) {
				if (v.handle.valid()) { m_engine.destroyPipeline(v.handle); }
			}
			if (e.layout.valid()) { m_engine.destroyBindingLayout(e.layout); }
			e.layout       = {};
			e.layoutFailed = false;
			e.variants.clear();
			e.asset = next;
			e.ok    = true;
			return true;
		}

		// graphics ⇔ compute が変わったら、中身の作り直しはできないので破棄する (次に使うときに作る。ハンドルは変わる)
		if (next.compute != e.asset.compute) {
			for (auto& v : e.variants) {
				if (v.handle.valid()) { m_engine.destroyPipeline(v.handle); }
			}
			e.variants.clear();
			if (e.layout.valid()) { m_engine.destroyBindingLayout(e.layout); }
			e.layout       = {};
			e.layoutFailed = false;
			e.asset        = next;
			return true;
		}

		// ---- バインディングレイアウト ----
		BindingLayoutHandle layout = e.layout;
		bool newLayout = false;
		if (!e.layout.valid() || layoutKey(next.layout) != layoutKey(e.asset.layout)) {
			GfxBindingLayoutDesc d = next.layout;
			d.debugName = e.debugName.c_str();
			layout = m_engine.createBindingLayout(d);
			if (!layout.valid()) {
				error(e.path + ": " + gfxText(GfxMsg::LayoutKept));
				return false;
			}
			newLayout = true;
		}
		auto dropNewLayout = [&]() { if (newLayout) { m_engine.destroyBindingLayout(layout); } };

		// ---- シェーダー ----
		ShaderHandle vs, ps, cs;
		if (next.compute) {
			cs = loadShader(e, next.cs, ShaderStage::Compute, "cs");
			if (!cs.valid()) { dropNewLayout(); return false; }
		} else {
			vs = loadShader(e, next.vs, ShaderStage::Vertex, "vs");
			if (next.ps.used()) { ps = loadShader(e, next.ps, ShaderStage::Fragment, "ps"); }
			if (!vs.valid() || (next.ps.used() && !ps.valid())) { dropNewLayout(); return false; }
		}

		// ---- パイプライン (失敗したら、作り直したものを元に戻す) ----
		struct Done { Variant* v; GfxGraphicsPipelineDesc g; GfxComputePipelineDesc c; };
		std::vector<Done> done;
		bool ok = true;
		std::string why;   // 作れなかった理由 (分かれば)
		for (auto& v : e.variants) {
			if (!v.handle.valid()) {
				continue;
			}
			Done d{ &v, {}, {} };
			bool updated = false;
			if (v.computeVariant) {
				m_engine.getPipelineDesc(v.handle, d.c);
				GfxComputePipelineDesc nd;
				nd.bindingLayout = layout;
				nd.cs            = cs;
				nd.debugName     = e.debugName.c_str();
				updated = m_engine.updatePipeline(v.handle, nd);
			} else {
				m_engine.getPipelineDesc(v.handle, d.g);
				GfxGraphicsPipelineDesc nd = next.state;
				nd.bindingLayout    = layout;
				nd.vs               = vs;
				nd.ps               = ps;
				nd.numRenderTargets = v.targets.numRenderTargets;
				for (uint32_t i = 0; i < GFX_MAX_RENDER_TARGETS; ++i) {
					nd.rtvFormats[i] = i < v.targets.numRenderTargets ? v.targets.rtvFormats[i] : GfxFormat::Unknown;
				}
				nd.dsvFormat   = v.targets.dsvFormat;
				nd.sampleCount = v.targets.sampleCount;
				nd.debugName   = e.debugName.c_str();
				updated = m_engine.updatePipeline(v.handle, nd);
				if (!updated) {
					why = explainGraphicsFailure(m_engine, nd);
				}
			}
			if (!updated) {
				ok = false;
				break;
			}
			done.push_back(d);
		}
		if (!ok) {
			for (auto& d : done) {
				if (d.v->computeVariant) {
					m_engine.updatePipeline(d.v->handle, d.c);
				} else                     {
					m_engine.updatePipeline(d.v->handle, d.g);
				}
			}
			dropNewLayout();
			error(e.path + ": " + gfxText(GfxMsg::PipelineKept, (why.empty() ? gfxText(GfxMsg::SeeDebug) : why)));
			return false;
		}

		if (newLayout) {
			if (e.layout.valid()) { m_engine.destroyBindingLayout(e.layout); }   // GPU が使い終わるまでエンジンが解放を遅らせる
			e.layout = layout;
		}
		e.layoutFailed = false;
		// 前に作れなかった組み合わせは、次に使うときにもう一度作る
		e.variants.erase(std::remove_if(e.variants.begin(), e.variants.end(), [](const Variant& v) { return !v.handle.valid(); }), e.variants.end());
		e.asset = next;
		return true;
	}

	bool PipelineLibrary::reload(const std::string& path)
	{
		Entry* e = entry(path);
		e->watch.reset();
		PipelineAsset next;
		if (!readAsset(*e, next)) {
			if (e->ok) {
				error(path + ": " + gfxText(GfxMsg::AssetKept));
			}
			return false;
		}
		return apply(*e, next);
	}

	PipelineLibrary::PollResult PipelineLibrary::poll()
	{
		PollResult result;
		const auto now = FileWatch::Clock::now();
		if (now - m_lastPoll < m_pollInterval) {
			return result;
		}
		m_lastPoll = now;
		std::vector<std::string> changed;
		for (auto& e : m_entries) {
			if (e->watch.changed(now, m_debounce)) {
				changed.push_back(e->path);
			}
		}
		for (const auto& path : changed) {
			(reload(path) ? result.reloaded : result.failed).push_back(path);
		}
		return result;
	}

	bool PipelineLibrary::set(const std::string& path, const PipelineAsset& asset)
	{
		return apply(*entry(path), asset);
	}

	bool PipelineLibrary::save(const std::string& path)
	{
		Entry* e = entry(path);
		if (!e->ok) {
			error(path + ": " + gfxText(GfxMsg::NoAssetToSave));
			return false;
		}
		std::string err;
		if (!writeTextFileAtomic(e->watch.path(), gfxJsonStringify(pipelineAssetToJson(e->asset)) + "\n", &err)) {
			error(path + ": " + err);
			return false;
		}
		e->watch.reset();
		return true;
	}

	void PipelineLibrary::clear()
	{
		for (auto& e : m_entries) {
			for (auto& v : e->variants) {
				if (v.handle.valid()) {
					m_engine.destroyPipeline(v.handle);
				}
			}
			if (e->layout.valid()) {
				m_engine.destroyBindingLayout(e->layout);
			}
		}
		m_entries.clear();
	}
} // namespace Gfx::Rg
