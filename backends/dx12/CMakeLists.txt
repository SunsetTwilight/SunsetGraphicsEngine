# ============================================================
#  gfx_dx12.dll  (Windows 専用)
#
#  エクスポート:
#    GFX_GetABIInfo()      → ABI バージョン / 構造体サイズ
#    GFX_CreateBackend()   → IBackendPlugin*
#    GFX_DestroyBackend()  → void
#
#  依存:
#    d3d12.lib / dxgi.lib / dxguid.lib (Windows SDK)
#    DXC のヘッダー (cmake/GfxDxc.cmake。dxcompiler.dll は実行時に LoadLibrary する)
# ============================================================
add_library(gfx_dx12 SHARED
    # 宣言 (DX12Device.h がすべてを include する)
    DX12Common.h          # 共通の include と前方宣言
    DX12Utils.h           # フォーマット変換と小さなヘルパー
    DX12Descriptors.h     # ディスクリプタヒープと一時リング
    DX12CommandBuffer.h
    DX12Resources.h       # RenderTarget / DepthStencil とリソースの補助構造体
    DX12SwapChain.h
    DX12Pipeline.h
    DX12Device.h
    DX12ShaderCompiler.h  # DXC による HLSL のコンパイル
    # 実装
    DX12Export.cpp        # vtable と DLL のエクスポート関数
    DX12Device.cpp        # 初期化 / submit / 遅延解放 / ディスクリプタ / バッファ / Compute / クエリ
    DX12Pipeline.cpp      # グラフィックスパイプラインとバインディングレイアウト
    DX12Raytracing.cpp    # BLAS / TLAS / RT パイプライン
    DX12CommandBuffer.cpp # コマンドの記録と状態追跡
    DX12Resources.cpp     # テクスチャ / ビュー / サンプラー、RT / DS
    DX12SwapChain.cpp
    DX12ShaderCompiler.cpp
    DX12ShaderReflection.cpp  # シェーダーのリフレクション (ABI の POD への変換)
    DX12Reload.cpp            # シェーダー / パイプラインの作り直し (ホットリロード)
)

target_link_libraries(gfx_dx12 PRIVATE
    gfx_abi
    gfx_schema
    gfx_options
    d3d12
    dxgi
    dxguid
)

# ---- DXC ----
# すべての HLSL を DXC で DXIL にコンパイルする。dxcapi.h / d3d12shader.h は DXC のものを使う
# (Windows SDK の d3d12shader.h より先に見つかるように、通常のインクルードパスとして追加する)
target_include_directories(gfx_dx12 PRIVATE "${GFX_DXC_INCLUDE_DIR}")

# ---- シンボル可視性 ----
# WINDOWS_EXPORT_ALL_SYMBOLS=OFF にすることで
# __declspec(dllexport) を付けた関数だけをエクスポートする
set_target_properties(gfx_dx12 PROPERTIES
    WINDOWS_EXPORT_ALL_SYMBOLS OFF
    OUTPUT_NAME "gfx_dx12"
    PREFIX      ""          # lib プレフィックスを付けない
    EXPORT_NAME dx12
)
# アプリはリンクしない (本体 DLL が実行時にロードする)。配置用に名前空間付きの名前を用意する
add_library(SunsetGraphicsEngine::dx12 ALIAS gfx_dx12)

target_compile_definitions(gfx_dx12 PRIVATE
    GFX_BUILDING_DLL
    UNICODE
    _UNICODE
    WIN32_LEAN_AND_MEAN
    NOMINMAX               # <windows.h> の min/max マクロを抑制
)

if(GFX_INSTALL)
    install(TARGETS gfx_dx12 EXPORT SunsetGraphicsEngineTargets
        RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
        ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
    )
endif()

message(STATUS "[SunsetGraphicsEngine] ターゲット: gfx_dx12.dll")
