#include <xui/xui.hpp>
#include <xui/lang/xui.hpp>
#include <xui/style/xss.hpp>
#include <algorithm>
#include <chrono>
#include <fstream>
#include <iterator>
#include <filesystem>
#include <cmath>
#include <cctype>
#include <exception>

namespace xui {
	namespace {
		using Clock = std::chrono::steady_clock;

		bool readPath(std::string_view path, std::string& output) {
			std::ifstream file(std::string(path), std::ios::binary);
			if (!file) return false;
			output.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
			return true;
		}

		std::optional<std::string> readImportedPath(void*, std::string_view path) {
			std::string contents;
			if (!readPath(path, contents)) return std::nullopt;
			return contents;
		}

		struct InitialWindowConfig {
			std::string title = "Xui";
			u32 width = 720, height = 440;
			f32 cornerRadius = 0.f;
			u32 borderColor = 0;
		};

		std::string_view expressionString(const Document& document, const StringInterner& strings, u32 expression) {
			if (expression >= document.exprs.size()) return {};
			const XExpr& value = document.exprs[expression];
			if (value.kind == XExprKind::String || value.kind == XExprKind::Name) return strings.view(value.name);
			return {};
		}

		bool initialDimension(const Atom& atom, u32& out) {
			if (atom.kind != AtomKind::Number || (atom.unit != Unit::None && atom.unit != Unit::Px) ||
				!std::isfinite(atom.num) || atom.num <= 0.f || atom.num > 32768.f) return false;
			out = static_cast<u32>(std::lround(atom.num));
			return out > 0;
		}

		InitialWindowConfig authoredWindowConfig(const Document& document, StyleSheet& styles,
			StringInterner& strings, u32 theme) {
			InitialWindowConfig config;
			if (document.roots.empty()) return config;
			const XNode& root = document.nodes[document.roots.front()];
			std::optional<std::string> documentTitle;
			std::optional<std::pair<u32, u32>> documentSize;
			for (const XArg& arg : document.argsOf(root)) {
				const std::string_view name = strings.view(arg.name);
				if (name == "title") {
					const std::string_view value = expressionString(document, strings, arg.expr);
					if (!value.empty()) documentTitle = std::string(value);
				}
				else if (name == "size" && arg.expr < document.exprs.size()) {
					const XExpr& value = document.exprs[arg.expr];
					if (value.kind == XExprKind::Size && value.num > 0.f && value.num2 > 0.f && value.num <= 32768.f && value.num2 <= 32768.f)
						documentSize = std::pair{ static_cast<u32>(std::lround(value.num)), static_cast<u32>(std::lround(value.num2)) };
				}
			}

			std::vector<StrId> classes;
			StrId id{};
			for (const XProp& prop : document.propsOf(root)) {
				const std::string_view name = strings.view(prop.name);
				const std::string_view value = expressionString(document, strings, prop.expr);
				if (name == "id" && !value.empty()) id = strings.intern(value);
				else if (name == "class") {
					std::size_t start = 0;
					while (start < value.size()) {
						while (start < value.size() && std::isspace(static_cast<unsigned char>(value[start]))) ++start;
						std::size_t end = start;
						while (end < value.size() && !std::isspace(static_cast<unsigned char>(value[end]))) ++end;
						if (end > start) classes.push_back(strings.intern(value.substr(start, end - start)));
						start = end;
					}
				}
			}
			MatchInput input; input.type = root.type; input.id = id; input.classes = classes;
			const StyleSetId set = styles.match(input);
			PropTable resolved{};
			styles.resolve(set, stateBit(State::Resting), theme, resolved);
			if (resolved.has(PropId::WindowTitle)) {
				const StyleValue& title = resolved.get(PropId::WindowTitle);
				if (title.count && (title.atoms[0].kind == AtomKind::String || title.atoms[0].kind == AtomKind::Ident))
					config.title.assign(strings.view(title.atoms[0].str()));
			}
			if (resolved.has(PropId::Size)) {
				const StyleValue& size = resolved.get(PropId::Size);
				u32 width = 0, height = 0;
				if (size.count >= 2 && initialDimension(size.atoms[0], width) && initialDimension(size.atoms[1], height))
					{ config.width = width; config.height = height; }
			}
			if (resolved.has(PropId::Radius)) {
				const StyleValue& radius = resolved.get(PropId::Radius);
				if (radius.count && radius.atoms[0].kind == AtomKind::Number &&
					(radius.atoms[0].unit == Unit::None || radius.atoms[0].unit == Unit::Px))
					config.cornerRadius = std::clamp(radius.atoms[0].num, 0.f, 64.f);
			}
			// A rounded custom-chrome window needs its own background colour for the native
			// frame border; otherwise DWM's default light line steps along the corner arc.
			if (config.cornerRadius > 0.f && resolved.has(PropId::Bg)) {
				const StyleValue& bg = resolved.get(PropId::Bg);
				if (bg.count && bg.atoms[0].kind == AtomKind::Color)
					config.borderColor = bg.atoms[0].bits;
			}
			if (documentTitle) config.title = std::move(*documentTitle);
			if (documentSize) { config.width = documentSize->first; config.height = documentSize->second; }
			return config;
		}
	}

	Xui::~Xui() { shutdown(); }

	void Xui::setError(std::string message) { m_error = std::move(message); }

	bool Xui::readFile(std::string_view path, std::string& output) {
		if (readPath(path, output)) return true;
		setError("Could not read file: " + std::string(path));
		return false;
	}

	bool Xui::loadFont(std::string_view path, std::string_view family, u16 weight) {
		if (m_attached) { setError("Fonts must be loaded before attach()."); return false; }
		std::string bytes, fontError;
		if (!readFile(path, bytes)) return false;
		const FontHandle handle = m_text.loadFont(bytes, &fontError);
		if (!handle.valid()) { setError("Could not load font '" + std::string(path) + "': " + fontError); return false; }
		m_fonts.push_back({ std::string(family), weight, handle });
		m_error.clear();
		return true;
	}

	bool Xui::loadXui(std::string_view path) {
		if (m_attached) { setError("The UI document must be loaded before attach()."); return false; }
		m_assets.validationWarnings.clear();
		auto program = xui::loadXui(path, readImportedPath, nullptr, m_strings);
		if (!program) {
			setError(program.error().format());
			return false;
		}
		auto valid = validate(*program, XuiSchema::withCoreWidgets(), m_strings, {m_options.warningsAsErrors});
		if (!valid) { setError(valid.error().format()); return false; }
		if (program->files.empty()) { setError("The .xui loader returned no documents."); return false; }
		m_program = std::move(*program);
		m_assets.document = m_program.files.front();
		m_assets.validationWarnings = std::move(valid->warnings);
		std::error_code pathError;
		const std::filesystem::path absolutePath = std::filesystem::absolute(std::filesystem::path(path), pathError);
		m_assetDirectory = (pathError ? std::filesystem::path(path) : absolutePath).parent_path().string();
		m_hasXui = true;
		m_error.clear();
		return true;
	}

	bool Xui::loadXss(std::string_view path) {
		if (m_attached) { setError("The stylesheet must be loaded before attach()."); return false; }
		std::string source;
		if (!readFile(path, source)) return false;
		auto styles = compileXss(source, path, m_strings);
		if (!styles) { setError(styles.error().format()); return false; }
		m_assets.styles = std::move(*styles);
		m_hasXss = true;
		m_error.clear();
		return true;
	}

	bool Xui::setTheme(std::string_view name) {
		if (!m_hasXss || name.empty()) { setError("Load a .xss stylesheet and provide a theme name before selecting a theme."); return false; }
		const auto index = m_assets.styles.themeIndex(m_strings.intern(name));
		if (!index) { setError("The loaded .xss file has no theme named '" + std::string(name) + "'."); return false; }
		m_themeName.assign(name);
		if (m_attached && !m_runtime.setTheme(name)) { setError("Could not activate the requested .xss theme."); return false; }
		m_error.clear();
		return true;
	}

	bool Xui::attach(Renderer& renderer, Platform& platform) {
		if (m_attached) { setError("Xui is already attached."); return false; }
		if (!m_hasXui || !m_hasXss) { setError("Load both a .xui document and a .xss stylesheet before attach()."); return false; }

		m_renderer = &renderer;
		m_platform = &platform;
		if (!m_platform->init({ m_options.appName, true })) {
			setError("Could not initialize the platform backend."); shutdown(); return false;
		}
		m_platformReady = true;

		const u32 activeTheme = m_themeName.empty() ? 0u : m_assets.styles.themeIndex(m_strings.intern(m_themeName)).value_or(0u);
		InitialWindowConfig initial = authoredWindowConfig(m_assets.document, m_assets.styles, m_strings, activeTheme);
		if (m_options.windowTitleOverride || m_options.windowTitle != "Xui") initial.title = m_options.windowTitle;
		if (m_options.windowWidthOverride || m_options.width != 720) initial.width = m_options.width;
		if (m_options.windowHeightOverride || m_options.height != 440) initial.height = m_options.height;
		WindowDesc windowDesc;
		windowDesc.title = initial.title;
		windowDesc.width = initial.width;
		windowDesc.height = initial.height;
		windowDesc.minWidth = m_options.minWidth; windowDesc.minHeight = m_options.minHeight;
		windowDesc.resizable = m_options.resizable; windowDesc.visible = m_options.visible;
		windowDesc.glContext = m_options.glContext;
		// Window[platformTopMenu: false] requests client-drawn chrome; the backend either hosts
		// it (borderless + native drag/snap on Windows) or keeps native decorations and reports
		// the fallback through Platform::setDecorated.
		windowDesc.decorations = !documentUsesClientChrome(m_assets.document, m_strings);
		windowDesc.cornerRadius = initial.cornerRadius;
		windowDesc.chromeBorderColor = initial.borderColor;
		m_window = m_platform->createWindow(windowDesc);
		if (!m_window.valid()) { setError("Could not create the application window."); shutdown(); return false; }
		m_platform->makeGlCurrent(m_window);

		const Vec2i pixels = m_platform->windowSizePixels(m_window);
		const f32 dpi = m_platform->dpiScale(m_window);
		if (pixels.x <= 0 || pixels.y <= 0 || !m_renderer->init({ u32(pixels.x), u32(pixels.y), dpi,
				m_platform->nativeWindowHandle(m_window), m_options.vsync })) {
			const std::string_view detail = m_renderer->lastError();
			setError(detail.empty() ? "Could not initialize the renderer backend."
				: "Could not initialize the renderer backend: " + std::string(detail));
			shutdown(); return false;
		}
		m_rendererReady = true;
	m_runtime.setRenderer(&renderer);
	m_runtime.setAssetDirectory(m_assetDirectory);
	m_platform->setLiveResizeHook(m_window, renderFrameThunk, this);
	m_runtime.setPlatformWindow(m_platform, m_window);
		m_widthPixels = u32(pixels.x); m_heightPixels = u32(pixels.y);
		if (!m_text.initAtlas(m_renderer, m_options.atlasSize)) {
			setError("Could not initialize the glyph atlas."); shutdown(); return false;
		}

		const FontHandle defaultFont = m_fonts.empty() ? FontHandle{} : m_fonts.front().handle;
		if (!m_runtime.build(m_program, m_assets.styles, m_strings, m_text, defaultFont, m_error)) {
			shutdown(); return false;
		}
		m_runtime.setWindowMetadata(initial.title, initial.width, initial.height);
		if (defaultFont.valid()) {
			for (const FontFace& font : m_fonts) {
				if (!m_runtime.registerFont(font.family, font.weight, font.handle, m_error)) {
					shutdown();
					return false;
				}
			}
		}
		if (!m_themeName.empty() && !m_runtime.setTheme(m_themeName)) {
			setError("Could not activate the requested .xss theme."); shutdown(); return false;
		}
		m_runtime.setEventHandler(m_eventHandler, m_eventContext);
		m_runtime.setInputValidationHandler(m_inputValidationHandler, m_inputValidationContext);
		m_runtime.setReducedMotion(m_platform->prefersReducedMotion());
		m_attached = true;
		m_primarySurface = m_renderer->primarySurface();
		reconcileFloatingPanels();
		m_error.clear();
		return true;
	}

	int Xui::run(XuiRunOptions options) {
		if (!m_attached || !m_renderer || !m_platform) { setError("Call attach() before run()."); return 1; }
		auto anyWindowVisible = [&]() {
			if (m_platform->windowVisible(m_window)) return true;
			return std::any_of(m_floatingSurfaces.begin(), m_floatingSurfaces.end(), [&](const FloatingPanelSurface& surface) {
				return m_platform->windowVisible(surface.window);
			});
		};
		bool running = true, redraw = true;
		bool wasVisible = anyWindowVisible();
		m_runtime.setAnimationsPaused(!wasVisible);
		const auto start = Clock::now();
		m_lastTick = start;
		m_tickDeadline = m_tickIntervalMs && wasVisible
			? start + std::chrono::milliseconds(m_tickIntervalMs) : Clock::time_point{};
		m_stats = {};
		while (running) {
			if (m_externalRedraw.exchange(false, std::memory_order_acq_rel))
				redraw = true;
			redraw |= drainInvocations();
			bool resized = false;
			Event event;
			while (m_platform->pumpEvents(event)) {
				bool consumed = false;
				FloatingPanelSurface* floating = nullptr;
				for (FloatingPanelSurface& candidate : m_floatingSurfaces)
					if (candidate.window == event.window) {
						floating = &candidate;
						break;
					}
				if (floating) {
					if (event.type == EventType::Quit || event.type == EventType::CloseRequest) {
						m_runtime.clearDockDropPreview(floating->id);
						const auto value = m_runtime.value(floating->id);
						if (value) if (const auto* dock = std::get_if<DockPanelValue>(&*value)) {
							DockPanelValue inApp = *dock;
							inApp.closed = true;
							// The OS window is going away: stop requesting one, otherwise reconciliation
							// would immediately recreate it and the panel could never be closed.
							inApp.osWindow = false;
							m_runtime.setDockPanelNativeSurface(floating->id, false);
							m_runtime.setValue(floating->id, inApp);
						}
						const std::size_t index = static_cast<std::size_t>(floating - m_floatingSurfaces.data());
						destroyFloatingPanel(index); redraw = true; continue;
					}
					if (event.type == EventType::Resize || event.type == EventType::DpiChange) {
						if (auto value = m_runtime.value(floating->id)) if (auto* dock = std::get_if<DockPanelValue>(&*value)) {
							DockPanelValue resizedValue = *dock;
							const Vec2 logicalSize = m_platform->windowSizeLogical(floating->window);
							resizedValue.bounds.w = logicalSize.x; resizedValue.bounds.h = logicalSize.y;
							m_runtime.setValue(floating->id, resizedValue);
						}
						redraw = true; continue;
					}
					if (event.type == EventType::MouseDown && event.button == MouseButton::Left &&
						event.y < m_runtime.dockPanelHeaderHeight(floating->id) &&
						!m_runtime.dockPanelCloseButtonContains(floating->id, { event.x, event.y })) {
						const Vec2 windowPos = m_platform->windowPositionLogical(floating->window);
						floating->dragOffset = { event.screenX - windowPos.x, event.screenY - windowPos.y };
						floating->dragging = true;
						m_draggingFloatingPanel = floating->id;
						consumed = true;
					}
					const Rect panelRect = m_runtime.dockPanelRect(floating->id);
					event.x += panelRect.x; event.y += panelRect.y;
				}
				if (!m_draggingFloatingPanel.empty() && event.type == EventType::MouseMove) {
					auto dragged = std::find_if(m_floatingSurfaces.begin(), m_floatingSurfaces.end(), [&](const FloatingPanelSurface& candidate) { return candidate.id == m_draggingFloatingPanel; });
					if (dragged != m_floatingSurfaces.end()) {
						m_platform->setWindowPositionLogical(dragged->window, { event.screenX - dragged->dragOffset.x, event.screenY - dragged->dragOffset.y });
						Vec2 mainClient{};
						if (m_platform->screenToClient(m_window, { event.screenX, event.screenY }, mainClient))
							m_runtime.updateDockDropPreview(dragged->id, mainClient);
						else m_runtime.clearDockDropPreview(dragged->id);
						redraw = true;
					}
					consumed = true;
				}
				if (!m_draggingFloatingPanel.empty() && event.type == EventType::MouseUp && event.button == MouseButton::Left) {
					const std::string releasedPanel = m_draggingFloatingPanel;
					Vec2 mainClient{};
					if (m_platform->screenToClient(m_window, { event.screenX, event.screenY }, mainClient))
						m_runtime.redockPanelAt(releasedPanel, mainClient);
					m_runtime.clearDockDropPreview(releasedPanel);
					m_draggingFloatingPanel.clear(); redraw = true; consumed = true;
				}
				if (consumed) { reconcileFloatingPanels(); continue; }
				switch (event.type) {
				case EventType::Quit:
				case EventType::CloseRequest: if (!event.window.valid() || event.window == m_window) running = false; break;
				case EventType::MouseMove:
					redraw |= m_runtime.pointerMove({ event.x, event.y });
					m_platform->setCursor(m_runtime.cursorAt({ event.x, event.y }));
					break;
				case EventType::MouseEnter:
					redraw |= m_runtime.pointerMove({ event.x, event.y });
					m_platform->setCursor(m_runtime.cursorAt({ event.x, event.y }));
					break;
				case EventType::MouseLeave:
					redraw |= m_runtime.pointerLeave();
					m_platform->setCursor(CursorShape::Arrow);
					break;
				case EventType::MouseDown:
					if (event.button == MouseButton::Left || event.button == MouseButton::Right)
						redraw |= m_runtime.pointerDown({event.x, event.y}, event.button);
					break;
				case EventType::MouseUp:
					if (event.button == MouseButton::Left)
						redraw |= m_runtime.pointerUp({event.x, event.y});
					break;
				case EventType::Wheel:
					redraw |= m_runtime.scrollWheel({ event.x, event.y }, { event.dx, event.dy });
					break;
				case EventType::KeyDown:
					if (m_keyHandler && m_keyHandler(m_keyContext, event.key, event.mods))
						redraw = true;
					else if (!((event.key == Key::F3 || event.key == Key::F4) && event.repeat))
						redraw |= m_runtime.keyDown(event.key, event.mods, m_platform);
					break;
				case EventType::TextInput:
					if (event.codepoint)
						redraw |= m_runtime.textInput(event.codepoint);
					else if (event.text && *event.text)
						redraw |= m_runtime.textInput(event.text);
					break;
				case EventType::ImeCommit:
					m_runtime.imeCompose({});
					if (event.text && *event.text)
						redraw |= m_runtime.textInput(event.text);
					else
						redraw |= m_runtime.textInput(event.codepoint);
					break;
				case EventType::ImeCompose:
					redraw |= m_runtime.imeCompose(event.text ? event.text : "", event.selStart, event.selEnd);
					break;
				case EventType::FocusLost:
					redraw |= m_runtime.cancelImeComposition();
					break;
				case EventType::Resize:
				case EventType::DpiChange:
					resized = true;
					redraw = true;
					break;
				case EventType::Tick:
					redraw = true;
					break;
				default:
					break;
				}
				if (m_platform) {
					const Rect imeRect = m_runtime.imeCursorRect();
					if (!imeRect.empty())
						m_platform->setImeCursorRect(event.window.valid() ? event.window : m_window, imeRect);
				}
				reconcileFloatingPanels();
			}
			if (!running) break;
			if (m_externalRedraw.exchange(false, std::memory_order_acq_rel))
				redraw = true;
			redraw |= drainInvocations();
			const bool visible = anyWindowVisible();
			if (visible != wasVisible) {
				m_runtime.setAnimationsPaused(!visible);
				wasVisible = visible;
				if (visible) {
					redraw = true;
					m_lastTick = Clock::now();
					m_tickDeadline = m_tickIntervalMs ? m_lastTick + std::chrono::milliseconds(m_tickIntervalMs) : Clock::time_point{};
				}
				else redraw = false;
			}
			if (!visible) redraw = false;
			const auto loopNow = Clock::now();
			if (visible && m_tickHandler && m_tickIntervalMs && m_tickDeadline != Clock::time_point{} && loopNow >= m_tickDeadline) {
				const f64 elapsed = std::chrono::duration<f64>(loopNow - m_lastTick).count();
				m_lastTick = loopNow;
				m_tickDeadline = loopNow + std::chrono::milliseconds(m_tickIntervalMs);
				redraw |= m_tickHandler(m_tickContext, elapsed);
			}
			// Enabling the FPS overlay opts into continuous rendering so it measures actual
			// throughput instead of counting its own 250 ms idle refresh timer as 4 FPS.
			if (visible && (options.redrawContinuously || m_runtime.fpsCounterEnabled())) redraw = true;
			if (visible) redraw |= m_runtime.updateTimers();

			const Vec2i pixels = m_platform->windowSizePixels(m_window);
			const f32 dpi = m_platform->dpiScale(m_window);
			if (pixels.x > 0 && pixels.y > 0 &&
				(resized || u32(pixels.x) != m_widthPixels || u32(pixels.y) != m_heightPixels)) {
				m_renderer->resize(u32(pixels.x), u32(pixels.y), dpi);
				m_widthPixels = u32(pixels.x);
				m_heightPixels = u32(pixels.y);
				redraw = true;
			}
			if (visible && redraw) {
				// Programmatic dock changes (startup profiles, value-API calls that float a panel)
				// have no input event to trigger reconciliation; do it for every frame that draws.
				reconcileFloatingPanels();
				renderFrame();
				redraw = false;
			}

			m_stats.elapsedSeconds = std::chrono::duration<f64>(Clock::now() - start).count();
			if (options.maxSeconds > 0 && m_stats.elapsedSeconds >= options.maxSeconds) break;
			// FPS sampling schedules a bounded 250 ms refresh through nextTimerDelay().
			// It never inserts a wait into continuous redraw/profile mode.
			if (!redraw && (!options.redrawContinuously || !visible)) {
				f64 timerDelay = visible ? m_runtime.nextTimerDelay() : -1.0;
				if (visible && m_tickHandler && m_tickIntervalMs && m_tickDeadline != Clock::time_point{}) {
					const f64 tickDelay = std::chrono::duration<f64>(m_tickDeadline - Clock::now()).count();
					if (timerDelay < 0.0 || tickDelay < timerDelay) timerDelay = tickDelay;
				}
				if (options.maxSeconds > 0) {
					const f64 remaining = std::max(0.0, options.maxSeconds - m_stats.elapsedSeconds);
					const f64 wait = timerDelay < 0 ? remaining : std::min(remaining, timerDelay);
					// A zero timeout means "wait indefinitely" in Platform. A timer already due
					// must instead be processed by the next loop iteration; passing zero here can
					// strand animations, caret blinks, or bounded runs until unrelated input arrives.
					if (wait > 0.0) m_platform->waitEvents(wait);
				}
				else if (timerDelay < 0.0) m_platform->waitEvents(0.0);
				else if (timerDelay > 0.0) m_platform->waitEvents(timerDelay);
			}
		}
		m_stats.elapsedSeconds = std::chrono::duration<f64>(Clock::now() - start).count();
		if (m_stats.elapsedSeconds > 0) m_stats.framesPerSecond = f64(m_stats.frames) / m_stats.elapsedSeconds;
		m_error.clear();
		return 0;
	}

	/// One full layout/paint/present pass at the window's current size. Called from the normal
	/// loop when a redraw is pending and from the platform's live-resize hook, which fires from
	/// inside the modal sizing loop on Windows — the only place that can still draw mid-drag.
	/// Reading sizes every call keeps renderer backbuffer, DPI, and layout in step per step.
	void Xui::renderFrame() {
		if (!m_attached || !m_renderer || !m_platform || !m_window.valid())
			return;
		const Vec2 logical = m_platform->windowSizeLogical(m_window);
		const Vec2i pixels = m_platform->windowSizePixels(m_window);
		const f32 dpi = m_platform->dpiScale(m_window);
		m_text.beginFrame();
		m_runtime.setDrawBatchCount(m_painter.stats().drawCalls);
		m_runtime.setClipShapeCapFallbacks(m_painter.stats().clipShapeCapFallbacks);
		bool presented = false;
		if (pixels.x > 0 && pixels.y > 0) {
			m_platform->makeGlCurrent(m_window);
			m_renderer->makeSurfaceCurrent(m_primarySurface);
			if (u32(pixels.x) != m_widthPixels || u32(pixels.y) != m_heightPixels) {
				if (!m_renderer->resizeSurface(m_primarySurface, u32(pixels.x), u32(pixels.y), dpi))
					m_renderer->resize(u32(pixels.x), u32(pixels.y), dpi);
				m_widthPixels = u32(pixels.x);
				m_heightPixels = u32(pixels.y);
			}
			// Image intrinsic size is discovered during first paint; resolve layout again if needed.
			for (u8 pass = 0; pass < 2; ++pass) {
				m_runtime.layout(logical.x, logical.y, dpi);
				m_painter.begin(u32(pixels.x), u32(pixels.y), dpi);
				m_runtime.paint(m_painter, dpi);
				if (!m_runtime.takeImageLayoutInvalidation()) break;
			}
			const DrawList draw = m_painter.finish();
			m_renderer->beginFrame({ u32(pixels.x), u32(pixels.y), dpi, Color{0.04f, 0.05f, 0.08f, 1}, m_stats.frames });
			m_renderer->submit(draw);
			m_renderer->endFrame(); m_renderer->present(); m_platform->swapBuffers(m_window);
			presented = true;
		}
		for (FloatingPanelSurface& floating : m_floatingSurfaces) {
			const Vec2 logicalSize = m_platform->windowSizeLogical(floating.window);
			const Vec2i surfacePixels = m_platform->windowSizePixels(floating.window);
			const f32 surfaceDpi = m_platform->dpiScale(floating.window);
			// A tear-off window is created hidden and painted once before it is revealed; after
			// that, a hidden or minimized window pauses painting like the main window does.
			if ((floating.shown && !m_platform->windowVisible(floating.window)) || logicalSize.x <= 0 ||
				logicalSize.y <= 0 || surfacePixels.x <= 0 || surfacePixels.y <= 0)
				continue;
			m_platform->makeGlCurrent(floating.window);
			if (!m_renderer->makeSurfaceCurrent(floating.surface)) continue;
			m_renderer->resizeSurface(floating.surface, u32(surfacePixels.x), u32(surfacePixels.y), surfaceDpi);
			const Rect panelRect = m_runtime.dockPanelRect(floating.id);
			m_painter.begin(u32(surfacePixels.x), u32(surfacePixels.y), surfaceDpi);
			m_painter.pushTransform(Mat3::translate(-panelRect.x, -panelRect.y));
			m_painter.pushClip(panelRect);
			m_runtime.paintDockPanel(m_painter, surfaceDpi, floating.id);
			m_painter.popClip();
			m_painter.popTransform();
			const DrawList panelDraw = m_painter.finish();
			m_renderer->beginFrame({ u32(surfacePixels.x), u32(surfacePixels.y), surfaceDpi, Color{0.04f, 0.05f, 0.08f, 1}, m_stats.frames });
			m_renderer->submit(panelDraw); m_renderer->endFrame(); m_renderer->present(); m_platform->swapBuffers(floating.window);
			if (!floating.shown) { // first frame is in the back buffer: reveal without a blank flash
				m_platform->setWindowVisible(floating.window, true);
				floating.shown = true;
			}
			presented = true;
		}
		m_platform->makeGlCurrent(m_window);
		m_renderer->makeSurfaceCurrent(m_primarySurface);
		if (presented) ++m_stats.frames;
	}

	void Xui::reconcileFloatingPanels() {
		if (!m_platform || !m_renderer || !m_window.valid())
			return;
		const std::vector<std::string> ids = m_runtime.dockPanelIds();
		for (const std::string& id : ids) {
			const auto panelValue = m_runtime.value(id);
			const DockPanelValue* dock = panelValue ? std::get_if<DockPanelValue>(&*panelValue) : nullptr;
			const auto existing = std::find_if(m_floatingSurfaces.begin(), m_floatingSurfaces.end(), [&](const FloatingPanelSurface& surface) { return surface.id == id; });
			if (!dock || !dock->osWindow || !dock->floating) {
				if (existing != m_floatingSurfaces.end()) destroyFloatingPanel(static_cast<std::size_t>(existing - m_floatingSurfaces.begin()));
				m_runtime.setDockPanelNativeSurface(id, false);
				continue;
			}
			if (existing != m_floatingSurfaces.end()) continue;
			const Rect panelRect = m_runtime.dockPanelRect(id);
			if (panelRect.empty())
				continue;
			WindowDesc desc;
			desc.title = m_runtime.dockPanelTitle(id);
			desc.width = std::max(160u, u32(std::lround(panelRect.w)));
			desc.height = std::max(100u, u32(std::lround(panelRect.h)));
			desc.minWidth = 120;
			desc.minHeight = 80;
			desc.glContext = m_options.glContext;
			desc.shareContextWith = m_window;
			desc.visible = false;
			desc.decorations = m_runtime.dockPanelUsesNativeTitleBar(id);
			// Match the native window's corner treatment to the panel body so the surface does not
			// show square corners around a rounded panel.
			desc.cornerRadius = m_runtime.dockPanelRadius(id);
			const WindowHandle secondary = m_platform->createWindow(desc);
			if (!secondary.valid()) continue;
			const Vec2 mainOrigin = m_platform->windowClientScreenOrigin(m_window);
			const Vec2 outerPosition = m_platform->windowPositionLogical(secondary);
			const Vec2 clientOrigin = m_platform->windowClientScreenOrigin(secondary);
			m_platform->setWindowPositionLogical(secondary, {
				mainOrigin.x + panelRect.x - (clientOrigin.x - outerPosition.x),
				mainOrigin.y + panelRect.y - (clientOrigin.y - outerPosition.y) });
			m_platform->makeGlCurrent(secondary);
			const Vec2i size = m_platform->windowSizePixels(secondary);
			const RenderSurfaceHandle surface = m_renderer->createSurface({ u32(std::max(0, size.x)), u32(std::max(0, size.y)),
				m_platform->dpiScale(secondary), m_platform->nativeWindowHandle(secondary) });
			const bool surfaceUsable = surface.valid() && m_renderer->makeSurfaceCurrent(surface);
			m_platform->makeGlCurrent(m_window);
			if (!surfaceUsable) {
				if (surface.valid()) m_renderer->destroySurface(surface);
				m_platform->destroyWindow(secondary);
				continue;
			}
			m_floatingSurfaces.push_back({id, secondary, surface});
			m_platform->setLiveResizeHook(secondary, renderFrameThunk, this);
			m_runtime.setDockPanelNativeSurface(id, true);
		}
	}

	void Xui::destroyFloatingPanel(std::size_t index) {
		if (index >= m_floatingSurfaces.size())
			return;
		FloatingPanelSurface surface = std::move(m_floatingSurfaces[index]);
		m_platform->setLiveResizeHook(surface.window, nullptr, nullptr);
		m_platform->makeGlCurrent(m_window);
		m_renderer->makeSurfaceCurrent(m_primarySurface);
		m_renderer->destroySurface(surface.surface);
		m_platform->destroyWindow(surface.window);
		m_runtime.setDockPanelNativeSurface(surface.id, false);
		m_floatingSurfaces.erase(m_floatingSurfaces.begin() + static_cast<std::ptrdiff_t>(index));
	}

	void Xui::setEventHandler(UiEventFn handler, void* context) {
		m_eventHandler = handler;
		m_eventContext = context;
		if (m_attached)
			m_runtime.setEventHandler(handler, context);
	}

	void Xui::invoke(std::function<void()> work) {
		if (!work)
			return;
		{
			std::lock_guard lock(m_invocationMutex);
			m_invocations.push_back(std::move(work));
		}
		m_externalRedraw.store(true, std::memory_order_release);
		if (m_platform && m_window.valid())
			m_platform->wakeEventLoop();
	}

	void Xui::endUpdate() {
		if (m_runtime.endUpdate()) {
			m_externalRedraw.store(true, std::memory_order_release);
			if (m_platform && m_window.valid())
				m_platform->wakeEventLoop();
		}
	}

	bool Xui::drainInvocations() {
		std::deque<std::function<void()>> work;
		{
			std::lock_guard lock(m_invocationMutex);
			work.swap(m_invocations);
		}
		for (auto& callback : work) {
			try {
				callback();
			} catch (const std::exception& exception) {
				setError(std::string("UI-thread invocation failed: ") + exception.what());
			} catch (...) {
				setError("UI-thread invocation failed with an unknown exception");
			}
		}
		return !work.empty();
	}

	void Xui::setInputValidationHandler(UiInputValidationFn handler, void* context) {
		m_inputValidationHandler = handler;
		m_inputValidationContext = context;
		if (m_attached)
			m_runtime.setInputValidationHandler(handler, context);
	}

	void Xui::setTickHandler(XuiTickFn handler, void* context, u32 intervalMs) {
		m_tickHandler = handler;
		m_tickContext = context;
		m_tickIntervalMs = handler ? intervalMs : 0;
		const auto now = Clock::now();
		m_lastTick = now;
		m_tickDeadline = m_tickIntervalMs ? now + std::chrono::milliseconds(m_tickIntervalMs) : Clock::time_point{};
	}

	void Xui::setWindowTitle(std::string_view title) {
		if (m_platform && m_window.valid())
			m_platform->setWindowTitle(m_window, title);
		m_runtime.updateWindowTitle(title);
	}

	void Xui::shutdown() {
		{
			std::lock_guard lock(m_invocationMutex);
			m_invocations.clear();
		}
		m_externalRedraw.store(false, std::memory_order_release);
		m_tickHandler = nullptr;
		m_tickContext = nullptr;
		m_tickIntervalMs = 0;
		m_tickDeadline = {};
		m_runtime.setRenderer(nullptr);
		while (!m_floatingSurfaces.empty()) destroyFloatingPanel(m_floatingSurfaces.size() - 1);
		m_runtime.setPlatformWindow(nullptr, WindowHandle{});
		if (m_platform && m_window.valid()) m_platform->setLiveResizeHook(m_window, nullptr, nullptr);
		if (m_rendererReady && m_text.atlas()->ready()) m_text.atlas()->shutdown();
		if (m_rendererReady && m_renderer) m_renderer->shutdown();
		m_rendererReady = false;
		if (m_platform && m_window.valid()) m_platform->destroyWindow(m_window);
		m_window = {};
		if (m_platformReady && m_platform) m_platform->shutdown();
		m_platformReady = false;
		m_attached = false;
		m_primarySurface = {};
		m_renderer = nullptr; m_platform = nullptr;
	}

} // namespace xui
