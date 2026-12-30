/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "api/api_transcribes.h"

#include "api/api_text_entities.h"
#include "apiwrap.h"
#include "core/file_location.h"
#include "data/data_channel.h"
#include "data/data_document.h"
#include "data/data_document_media.h"
#include "data/data_peer.h"
#include "data/data_session.h"
#include "history/history.h"
#include "history/history_item.h"
#include "history/history_item_helpers.h"
#include "lang/lang_keys.h"
#include "main/main_account.h"
#include "main/main_app_config.h"
#include "main/main_session.h"
#include "main/main_session_settings.h"
#include "settings.h"
#include "settings/sections/settings_dictation.h"
#include "speech/speech_settings.h"
#include "speech/speech_transcriber.h"
#include "spellcheck/spellcheck_types.h"
#include "storage/file_download.h"
#include "ui/layers/generic_box.h"
#include "window/window_session_controller.h"

#include <algorithm>
#include <atomic>
#include <mutex>

#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QSaveFile>

#ifdef Q_OS_WIN
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif // Q_OS_WIN

namespace Api {
namespace {

constexpr auto kShownTextLimit = 0x8000; // Ui::Text::String parses no more

std::once_flag gLocalFeatureFlagsOnce;
std::atomic<bool> gAllowProtectedSaveForward{ true };
std::atomic<bool> gUnlockTtlPhotos{ true };
std::atomic<bool> gLocalSttEnabled{ true };
QByteArray gLocalSttRawJson;

void EnsureLocalFeatureFlagsLoaded() {
	std::call_once(gLocalFeatureFlagsOnce, [] {
		const auto candidates = {
			cExeDir() + u"local_stt.json"_q,
			cWorkingDir() + u"local_stt.json"_q,
		};
		for (const auto &path : candidates) {
			QFile f(path);
			if (!f.exists() || !f.open(QIODevice::ReadOnly)) {
				continue;
			}
			const auto raw = f.readAll();
			const auto doc = QJsonDocument::fromJson(raw);
			if (!doc.isObject()) {
				continue;
			}
			gLocalSttRawJson = raw;
			const auto obj = doc.object();
			if (obj.contains(u"enabled"_q)) {
				gLocalSttEnabled.store(obj.value(u"enabled"_q).toBool(true));
			}
			if (obj.contains(u"allow_protected_save_forward"_q)) {
				gAllowProtectedSaveForward.store(
					obj.value(u"allow_protected_save_forward"_q).toBool(true));
			}
			if (obj.contains(u"unlock_ttl_photos"_q)) {
				gUnlockTtlPhotos.store(
					obj.value(u"unlock_ttl_photos"_q).toBool(true));
			}
			break;
		}
	});
}

[[nodiscard]] QString LocalSttCachePath() {
	return cWorkingDir() + u"tdata/local_stt_cache.json"_q;
}

[[nodiscard]] DocumentData *ItemDocument(not_null<HistoryItem*> item) {
	const auto media = item->media();
	return media ? media->document() : nullptr;
}

[[nodiscard]] int Milliseconds(float64 seconds) {
	return int(base::SafeRound(seconds * 1000.));
}

void AppendUnits(
		Transcribes::Entry &entry,
		const std::vector<Speech::Transcriber::Unit> &units) {
	for (const auto &unit : units) {
		if (!entry.result.isEmpty() && !unit.join) {
			entry.result.append(QChar(' '));
		}
		const auto from = int(entry.result.size());
		entry.result.append(unit.text);
		entry.units.push_back({
			.from = from,
			.till = int(entry.result.size()),
			.startMs = Milliseconds(unit.start),
			.endMs = Milliseconds(unit.end),
		});
	}
}

void ShowDictationSettings(not_null<HistoryItem*> item) {
	const auto peer = item->history()->peer;
	if (const auto window = peer->session().tryResolveWindow(peer)) {
		window->show(Box(Settings::DictationBox, window->uiShow()));
	}
}

} // namespace

struct Transcribes::LocalBridgeState final {
	std::mutex mutex;
#ifdef Q_OS_WIN
	HMODULE module = nullptr;
	int (__cdecl *initFn)(const char *, const char *) = nullptr;
	int (__cdecl *transcribeFn)(
		const uint8_t *,
		size_t,
		const char *,
		char **,
		char **) = nullptr;
	void (__cdecl *freeStringFn)(char *) = nullptr;
	void (__cdecl *shutdownFn)(void) = nullptr;
#endif // Q_OS_WIN
	bool initialized = false;

	~LocalBridgeState() {
#ifdef Q_OS_WIN
		std::lock_guard<std::mutex> lock(mutex);
		if (initialized && shutdownFn) {
			shutdownFn();
			initialized = false;
		}
		if (module) {
			FreeLibrary(module);
			module = nullptr;
		}
#endif // Q_OS_WIN
	}
};

bool AllowProtectedSaveForward() {
	EnsureLocalFeatureFlagsLoaded();
	return gAllowProtectedSaveForward.load();
}

bool UnlockTtlPhotos() {
	EnsureLocalFeatureFlagsLoaded();
	return gUnlockTtlPhotos.load();
}

Transcribes::Transcribes(not_null<ApiWrap*> api)
: _session(&api->session())
, _api(&api->instance())
, _localBridge(std::make_shared<LocalBridgeState>()) {
	loadLocalSttConfig();
	loadLocalSttCache();
	crl::on_main(_session, [=] {
		Speech::VoiceOnDeviceValue(
			_session
		) | rpl::on_next([=](bool onDevice) {
			setOnDevice(onDevice);
		}, _session->lifetime());

		_session->account().sessionChanges(
		) | rpl::on_next([=] {
			_localId = FullMsgId();
			_local = nullptr;
		}, _session->lifetime());
	});
}

Transcribes::~Transcribes() {
	*_localAlive = false;
}

bool Transcribes::isRated(not_null<HistoryItem*> item) const {
	const auto transcriptionId = entry(item).transcriptionId;
	return transcriptionId
		&& _session->settings().isTranscriptionRated(transcriptionId);
}

void Transcribes::rate(not_null<HistoryItem*> item, bool isGood) {
	const auto transcriptionId = entry(item).transcriptionId;
	if (!transcriptionId) {
		return;
	}
	_api.request(MTPmessages_RateTranscribedAudio(
		item->history()->peer->input(),
		MTP_int(item->id),
		MTP_long(transcriptionId),
		MTP_bool(isGood))).send();
	_session->settings().markTranscriptionAsRated(transcriptionId);
	_session->saveSettings();
}

bool Transcribes::freeFor(not_null<HistoryItem*> item) const {
	if (const auto channel = item->history()->peer->asMegagroup()) {
		const auto owner = &channel->owner();
		return channel->levelHint() >= owner->groupFreeTranscribeLevel();
	}
	return false;
}

bool Transcribes::trialsSupport() {
	if (!_trialsSupport) {
		const auto count = _session->appConfig().get<int>(
			u"transcribe_audio_trial_weekly_number"_q,
			0);
		const auto until = _session->appConfig().get<int>(
			u"transcribe_audio_trial_cooldown_until"_q,
			0);
		_trialsSupport = (count > 0) || (until > 0);
	}
	return *_trialsSupport;
}

TimeId Transcribes::trialsRefreshAt() {
	if (_trialsRefreshAt < 0) {
		_trialsRefreshAt = _session->appConfig().get<int>(
			u"transcribe_audio_trial_cooldown_until"_q,
			0);
	}
	return _trialsRefreshAt;
}

int Transcribes::trialsCount() {
	if (_trialsCount < 0) {
		_trialsCount = _session->appConfig().get<int>(
			u"transcribe_audio_trial_weekly_number"_q,
			-1);
		return std::max(_trialsCount, 0);
	}
	return _trialsCount;
}

crl::time Transcribes::trialsMaxLengthMs() const {
	return 1000 * _session->appConfig().get<int>(
		u"transcribe_audio_trial_duration_max"_q,
		300);
}

void Transcribes::toggle(not_null<HistoryItem*> item) {
	const auto id = item->fullId();
	if (localSttEnabled(item)) {
		const auto &cur = entry(item);
		if (cur.pending || cur.requestId) {
			return;
		}
		if (cur.shown && !cur.failed && !cur.result.isEmpty()) {
			return;
		}
		transcribeLocalHttp(item);
		_session->data().requestItemResize(item);
		return;
	}
	auto i = _map.find(id);
	if (i == _map.end()) {
		if (onDevice(item)) {
			transcribeLocally(item);
		} else {
			load(item);
		}
		_session->data().requestItemResize(item);
	} else if (i->second.local
		&& (i->second.pending || i->second.result.isEmpty())) {
		forget(id);
		_session->data().requestItemResize(item);
	} else if (!i->second.requestId) {
		i->second.shown = !i->second.shown;
		if (i->second.roundview) {
			_session->data().requestItemViewRefresh(item);
		}
		_session->data().requestItemResize(item);
	}
}

void Transcribes::toggleSummary(not_null<HistoryItem*> item) {
	const auto id = item->fullId();
	auto i = _summaries.find(id);
	if (i == _summaries.end()) {
		summarize(item);
	} else if (!i->second.loading) {
		auto &entry = i->second;
		if (entry.result.empty()) {
			summarize(item);
		} else {
			entry.shown = entry.premiumRequired ? false : !entry.shown;
			_session->data().requestItemResize(item);
			if (entry.shown) {
				_session->data().requestItemShowHighlight(item);
			}
		}
	}
}

const Transcribes::Entry &Transcribes::entry(
		not_null<HistoryItem*> item) const {
	static auto empty = Entry();
	const auto id = item->fullId();
	const auto i = _map.find(id);
	if (i != _map.end()) {
		return i->second;
	}
	if (localSttEnabled(item)) {
		const auto key = LocalCacheKey(id);
		const auto cached = _localSttCache.find(key);
		if (cached != _localSttCache.end() && !cached->second.isEmpty()) {
			auto &inserted = _map.emplace(id, Entry{
				.result = cached->second,
				.shown = true,
				.local = true,
			}).first->second;
			return inserted;
		}
	}
	return empty;
}

bool Transcribes::localSttEnabled(not_null<HistoryItem*> item) const {
	if (!_localSttConfig.enabled) {
		return false;
	}
	const auto document = ItemDocument(item);
	return document && document->isVoiceMessage();
}

bool Transcribes::localSttCompleted(not_null<HistoryItem*> item) const {
	if (!localSttEnabled(item)) {
		return false;
	}
	const auto &e = entry(item);
	return e.shown && !e.pending && !e.failed && !e.result.isEmpty();
}

bool Transcribes::onDevice(not_null<HistoryItem*> item) const {
	if (!_onDevice) {
		return false;
	}
	const auto document = ItemDocument(item);
	return document && document->isVoiceMessage();
}

const SummaryEntry &Transcribes::summary(
		not_null<const HistoryItem*> item) const {
	static const auto empty = SummaryEntry();
	const auto i = _summaries.find(item->fullId());
	return (i != _summaries.end()) ? i->second : empty;
}

void Transcribes::apply(const MTPDupdateTranscribedAudio &update) {
	const auto id = update.vtranscription_id().v;
	const auto i = _ids.find(id);
	if (i == _ids.end()) {
		return;
	}
	const auto j = _map.find(i->second);
	if (j == _map.end()) {
		return;
	}
	const auto text = qs(update.vtext());
	j->second.result = text;
	j->second.pending = update.is_pending();
	if (const auto item = _session->data().message(i->second)) {
		if (j->second.roundview) {
			_session->data().requestItemViewRefresh(item);
		}
		_session->data().requestItemResize(item);
	}
}

void Transcribes::load(not_null<HistoryItem*> item) {
	if (!item->isHistoryEntry() || item->isLocal()) {
		return;
	}
	const auto toggleRound = [](not_null<HistoryItem*> item, Entry &entry) {
		if (const auto media = item->media()) {
			if (const auto document = media->document()) {
				if (document->isVideoMessage()) {
					entry.roundview = true;
					document->owner().requestItemViewRefresh(item);
				}
			}
		}
	};
	const auto id = item->fullId();
	const auto requestId = _api.request(MTPmessages_TranscribeAudio(
		item->history()->peer->input(),
		MTP_int(item->id)
	)).done([=](const MTPmessages_TranscribedAudio &result) {
		const auto &data = result.data();

		{
			const auto trialsCountChanged = data.vtrial_remains_num()
				&& (_trialsCount != data.vtrial_remains_num()->v);
			if (trialsCountChanged) {
				_trialsCount = data.vtrial_remains_num()->v;
			}
			const auto refreshAtChanged = data.vtrial_remains_until_date()
				&& (_trialsRefreshAt != data.vtrial_remains_until_date()->v);
			if (refreshAtChanged) {
				_trialsRefreshAt = data.vtrial_remains_until_date()->v;
			}
			if (trialsCountChanged) {
				ShowTrialTranscribesToast(_trialsCount, _trialsRefreshAt);
			}
		}

		auto &entry = _map[id];
		entry.requestId = 0;
		entry.pending = data.is_pending();
		entry.result = qs(data.vtext());
		entry.transcriptionId = data.vtranscription_id().v;
		_ids.emplace(entry.transcriptionId, id);
		if (const auto item = _session->data().message(id)) {
			toggleRound(item, entry);
			_session->data().requestItemResize(item);
		}
	}).fail([=](const MTP::Error &error) {
		auto &entry = _map[id];
		entry.requestId = 0;
		entry.pending = false;
		entry.failed = true;
		if (error.type() == u"MSG_VOICE_TOO_LONG"_q) {
			entry.toolong = true;
		}
		if (const auto item = _session->data().message(id)) {
			toggleRound(item, entry);
			_session->data().requestItemResize(item);
		}
	}).send();
	const auto document = ItemDocument(item);
	auto &entry = _map.emplace(id).first->second;
	entry.requestId = requestId;
	entry.shown = true;
	entry.failed = false;
	entry.pending = false;
	entry.round = document && document->isVideoMessage();
}

void Transcribes::transcribeLocally(not_null<HistoryItem*> item) {
	if (!item->isHistoryEntry() || item->isLocal()) {
		return;
	} else if (const auto previous = _localId) {
		forget(previous);
		requestResize(previous);
	}
	const auto id = item->fullId();
	auto &entry = _map.emplace(id).first->second;
	entry.shown = true;
	entry.pending = true;
	entry.local = true;
	_localId = id;
	_local = std::make_unique<Speech::Transcriber>(
		ItemDocument(item),
		id,
		[=](std::vector<Speech::Transcriber::Unit> units) {
			auto &entry = _map[id];
			const auto shown = (entry.result.size() < kShownTextLimit);
			AppendUnits(entry, units);
			if (shown) {
				requestResize(id);
			}
		},
		[=](Speech::TranscriptionResult result) {
			localFinished(id, result);
		});
	_local->start();
}

void Transcribes::localFinished(
		FullMsgId id,
		Speech::TranscriptionResult result) {
	using Result = Speech::TranscriptionResult;
	_localId = FullMsgId();
	_local = nullptr;
	auto &entry = _map[id];
	entry.pending = false;
	if (result == Result::Done) {
		entry.unrecognized = entry.result.isEmpty();
	} else if (result == Result::TooLong) {
		entry.failed = true;
		entry.toolong = true;
	} else {
		_map.remove(id);
	}
	if (const auto item = _session->data().message(id)) {
		_session->data().requestItemResize(item);
		if (result == Result::Unavailable) {
			ShowDictationSettings(item);
		}
	}
}

void Transcribes::setOnDevice(bool onDevice) {
	if (_onDevice == onDevice) {
		return;
	}
	_onDevice = onDevice;
	auto forgotten = std::vector<FullMsgId>();
	for (const auto &[id, entry] : _map) {
		if (!entry.round && entry.local != onDevice) {
			forgotten.push_back(id);
		}
	}
	for (const auto &id : forgotten) {
		forget(id);
	}
	if (_session->premium()) {
		for (const auto &id : forgotten) {
			requestResize(id);
		}
	} else {
		_session->data().requestVoiceMessagesResize();
	}
}

void Transcribes::forget(FullMsgId id) {
	const auto entry = _map.take(id);
	if (!entry) {
		return;
	} else if (entry->requestId) {
		_api.request(entry->requestId).cancel();
	}
	if (entry->transcriptionId) {
		_ids.remove(entry->transcriptionId);
	}
	if (_localId == id) {
		_localId = FullMsgId();
		_local = nullptr;
	}
}

void Transcribes::requestResize(FullMsgId id) {
	if (const auto item = _session->data().message(id)) {
		_session->data().requestItemResize(item);
	}
}

QString Transcribes::LocalCacheKey(FullMsgId id) {
	return QString::number(id.peer.value)
		+ u'_'
		+ QString::number(id.msg.bare);
}

void Transcribes::loadLocalSttConfig() {
	if (_localSttConfigLoaded) {
		return;
	}
	_localSttConfigLoaded = true;
	EnsureLocalFeatureFlagsLoaded();
	_localSttConfig.enabled = gLocalSttEnabled.load();
	_localSttConfig.rawJson = gLocalSttRawJson;
}

void Transcribes::loadLocalSttCache() {
	if (_localSttCacheLoaded) {
		return;
	}
	_localSttCacheLoaded = true;
	QFile f(LocalSttCachePath());
	if (!f.exists() || !f.open(QIODevice::ReadOnly)) {
		return;
	}
	const auto doc = QJsonDocument::fromJson(f.readAll());
	if (!doc.isObject()) {
		return;
	}
	const auto obj = doc.object();
	for (auto it = obj.begin(); it != obj.end(); ++it) {
		const auto text = it.value().toString().trimmed();
		if (!text.isEmpty()) {
			_localSttCache.emplace(it.key(), text);
		}
	}
}

void Transcribes::saveLocalSttCache() const {
	const auto path = LocalSttCachePath();
	QDir().mkpath(QFileInfo(path).absolutePath());
	QJsonObject obj;
	for (const auto &[k, v] : _localSttCache) {
		obj.insert(k, v);
	}
	QSaveFile out(path);
	if (out.open(QIODevice::WriteOnly)) {
		out.write(QJsonDocument(obj).toJson(QJsonDocument::Compact));
		out.commit();
	}
}

void Transcribes::transcribeLocalHttp(not_null<HistoryItem*> item) {
	if (!item->isHistoryEntry() || item->isLocal()) {
		return;
	}
	const auto document = ItemDocument(item);
	if (!document || !document->isVoiceMessage()) {
		return;
	}
	const auto id = item->fullId();
	auto &e = _map[id];
	e.shown = true;
	e.pending = true;
	e.failed = false;
	e.toolong = false;
	e.unrecognized = false;
	e.local = true;
	e.result = QString();
	requestResize(id);

	const auto media = document->createMediaView();
	const auto startUpload = [=](
			const std::shared_ptr<Data::DocumentMedia> &loadedMedia) {
		QByteArray bytes = loadedMedia->bytes();
		QString fname = document->filename();
		if (fname.isEmpty()) {
			fname = u"voice.ogg"_q;
		}
		if (bytes.isEmpty()) {
			const auto location = document->location(true);
			if (location.accessEnable()) {
				QFile f(location.name());
				if (f.open(QIODevice::ReadOnly)) {
					bytes = f.readAll();
				}
				location.accessDisable();
			}
		}
		if (bytes.isEmpty()) {
			finishLocalHttp(
				id,
				false,
				u"Could not read downloaded voice audio"_q);
			return;
		}
		sendLocalHttpAudio(id, bytes, fname);
	};

	if (media->loaded(true)) {
		startUpload(media);
		return;
	}
	if (document->size > Storage::kMaxFileInMemory) {
		finishLocalHttp(id, false, u"Voice file too large"_q);
		return;
	}
	if (!document->loading()) {
		document->save(id, QString());
	}
	auto &lifetime = _localHttpDownloads[id];
	lifetime.destroy();
	document->owner().documentLoadProgress(
	) | rpl::filter([=](not_null<DocumentData*> doc) {
		return (doc == document);
	}) | rpl::on_next([=](not_null<DocumentData*> doc) {
		if (media->loaded(true)) {
			_localHttpDownloads.remove(id);
			startUpload(media);
		} else if (!doc->loading()) {
			_localHttpDownloads.remove(id);
			finishLocalHttp(id, false, u"Voice download failed"_q);
		}
	}, lifetime);
}

void Transcribes::sendLocalHttpAudio(
		FullMsgId id,
		const QByteArray &bytes,
		const QString &filename) {
#ifndef Q_OS_WIN
	finishLocalHttp(
		id,
		false,
		u"Local STT DLL bridge is only supported on Windows"_q);
#else // Q_OS_WIN
	const auto bridge = _localBridge;
	const auto alive = _localAlive;
	const auto rawConfig = _localSttConfig.rawJson;
	const auto exeDir = cExeDir();
	const auto workDir = cWorkingDir();
	auto ext = QFileInfo(filename).suffix().trimmed().toLower();
	if (ext.isEmpty()) {
		ext = u"ogg"_q;
	}
	const auto extUtf8 = ext.toUtf8();
	const auto audioCopy = bytes;
	const auto session = _session;

	crl::async([=] {
		auto report = [=](bool ok, const QString &textOrError) {
			crl::on_main(session, [=] {
				if (!*alive) {
					return;
				}
				finishLocalHttp(id, ok, textOrError);
			});
		};

		std::lock_guard<std::mutex> lock(bridge->mutex);
		if (!bridge->module) {
			QString dllPath;
			for (const auto &dir : { exeDir, workDir }) {
				const auto candidate = dir + u"stt_bridge.dll"_q;
				if (QFileInfo::exists(candidate)) {
					dllPath = candidate;
					break;
				}
			}
			if (dllPath.isEmpty()) {
				report(
					false,
					u"Local STT unavailable: stt_bridge.dll not found next to Telegram.exe"_q);
				return;
			}
			const auto wpath = QDir::toNativeSeparators(dllPath).toStdWString();
			bridge->module = LoadLibraryExW(
				wpath.c_str(),
				nullptr,
				LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR
					| LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
			if (!bridge->module) {
				report(
					false,
					u"Failed to load stt_bridge.dll (Win32 error %1)"_q.arg(
						GetLastError()));
				return;
			}
			bridge->initFn = reinterpret_cast<decltype(bridge->initFn)>(
				GetProcAddress(bridge->module, "stt_init"));
			bridge->transcribeFn = reinterpret_cast<decltype(bridge->transcribeFn)>(
				GetProcAddress(bridge->module, "stt_transcribe_bytes"));
			bridge->freeStringFn = reinterpret_cast<decltype(bridge->freeStringFn)>(
				GetProcAddress(bridge->module, "stt_free_string"));
			bridge->shutdownFn = reinterpret_cast<decltype(bridge->shutdownFn)>(
				GetProcAddress(bridge->module, "stt_shutdown"));
			if (!bridge->initFn
				|| !bridge->transcribeFn
				|| !bridge->freeStringFn
				|| !bridge->shutdownFn) {
				FreeLibrary(bridge->module);
				bridge->module = nullptr;
				report(false, u"Invalid stt_bridge.dll exports"_q);
				return;
			}
		}

		if (!bridge->initialized) {
			QString baseDir = exeDir;
			if (!QFileInfo::exists(baseDir + u"stt_models"_q)
				&& !QFileInfo::exists(baseDir + u"models"_q)) {
				if (QFileInfo::exists(workDir + u"stt_models"_q)
					|| QFileInfo::exists(workDir + u"models"_q)) {
					baseDir = workDir;
				}
			}
			QByteArray effectiveJson = rawConfig;
			const auto obj = QJsonDocument::fromJson(rawConfig).object();
			if (!obj.contains(u"model_dir"_q)) {
				QString resolvedModelDir;
				if (QFileInfo::exists(baseDir + u"stt_models/encoder.int8.onnx"_q)) {
					resolvedModelDir = baseDir + u"stt_models"_q;
				} else if (QFileInfo::exists(baseDir + u"models/encoder.int8.onnx"_q)) {
					resolvedModelDir = baseDir + u"models"_q;
				}
				if (resolvedModelDir.isEmpty()) {
					report(
						false,
						u"Local STT unavailable: stt_models folder not found next to Telegram.exe"_q);
					return;
				}
				auto updated = obj;
				updated.insert(
					u"model_dir"_q,
					QDir::toNativeSeparators(resolvedModelDir));
				effectiveJson = QJsonDocument(updated).toJson(
					QJsonDocument::Compact);
			}
			const auto baseUtf8 = QDir::toNativeSeparators(baseDir).toUtf8();
			const int initRc = bridge->initFn(
				effectiveJson.constData(),
				baseUtf8.constData());
			if (initRc != 0) {
				report(
					false,
					u"Local STT model initialization failed (code %1)"_q.arg(
						initRc));
				return;
			}
			bridge->initialized = true;
		}

		char *outText = nullptr;
		char *outErr = nullptr;
		const int rc = bridge->transcribeFn(
			reinterpret_cast<const uint8_t*>(audioCopy.constData()),
			static_cast<size_t>(audioCopy.size()),
			extUtf8.constData(),
			&outText,
			&outErr);
		QString text = outText ? QString::fromUtf8(outText).trimmed() : QString();
		QString err = outErr ? QString::fromUtf8(outErr).trimmed() : QString();
		if (outText) {
			bridge->freeStringFn(outText);
		}
		if (outErr) {
			bridge->freeStringFn(outErr);
		}
		if (rc != 0) {
			report(
				false,
				err.isEmpty()
					? u"Local STT failed (code %1)"_q.arg(rc)
					: err);
			return;
		}
		if (text.isEmpty()) {
			report(false, u"No speech recognized"_q);
			return;
		}
		report(true, text);
	});
#endif // Q_OS_WIN
}

void Transcribes::finishLocalHttp(
		FullMsgId id,
		bool ok,
		const QString &textOrError) {
	auto &e = _map[id];
	e.shown = true;
	e.pending = false;
	e.local = true;
	e.failed = !ok;
	e.result = textOrError;
	if (ok) {
		_localSttCache[LocalCacheKey(id)] = textOrError;
		saveLocalSttCache();
	}
	requestResize(id);
}

void Transcribes::summarize(not_null<HistoryItem*> item) {
	if (!item->isHistoryEntry() || item->isLocal()) {
		return;
	}

	const auto id = item->fullId();
	const auto translatedTo = item->history()->translatedTo();
	const auto langCode = translatedTo
		? translatedTo.twoLetterCode()
		: QString();
	const auto requestId = _api.request(MTPmessages_SummarizeText(
		langCode.isEmpty()
			? MTP_flags(0)
			: MTP_flags(MTPmessages_summarizeText::Flag::f_to_lang),
		item->history()->peer->input(),
		MTP_int(item->id),
		langCode.isEmpty() ? MTPstring() : MTP_string(langCode),
		MTPstring() // tone
	)).done([=](const MTPTextWithEntities &result) {
		const auto &data = result.data();
		auto &entry = _summaries[id];
		entry.requestId = 0;
		entry.loading = false;
		entry.premiumRequired = false;
		entry.languageId = translatedTo;
		entry.result = TextWithEntities(
			qs(data.vtext()),
			Api::EntitiesFromMTP(_session, data.ventities().v));
		if (const auto item = _session->data().message(id)) {
			_session->data().requestItemTextRefresh(item);
			_session->data().requestItemShowHighlight(item);
		}
	}).fail([=](const MTP::Error &error) {
		auto &entry = _summaries[id];
		if (error.type() == u"SUMMARY_FLOOD_PREMIUM"_q) {
			entry.premiumRequired = true;
		}
		entry.requestId = 0;
		entry.shown = false;
		entry.loading = false;
		if (const auto item = _session->data().message(id)) {
			_session->data().requestItemTextRefresh(item);
		}
	}).send();

	auto &entry = _summaries.emplace(id).first->second;
	entry.requestId = requestId;
	entry.shown = true;
	entry.loading = true;

	item->setHasSummaryEntry();
	_session->data().requestItemResize(item);
}

void Transcribes::checkSummaryToTranslate(FullMsgId id) {
	const auto i = _summaries.find(id);
	if (i == _summaries.end() || i->second.result.empty()) {
		return;
	}
	const auto item = _session->data().message(id);
	if (!item) {
		return;
	}
	const auto translatedTo = item->history()->translatedTo();
	if (i->second.languageId != translatedTo) {
		i->second.result = tr::lng_contacts_loading(tr::now, tr::italic);
		summarize(item);
	}
}

} // namespace Api
