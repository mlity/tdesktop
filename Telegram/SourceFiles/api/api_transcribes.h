/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include "mtproto/sender.h"
#include "spellcheck/spellcheck_types.h"

class ApiWrap;

class QNetworkAccessManager;

namespace Main {
class Session;
} // namespace Main

namespace Speech {
class Transcriber;
enum class TranscriptionResult : uchar;
} // namespace Speech

namespace Api {

struct SummaryEntry {
	TextWithEntities result;
	LanguageId languageId;
	bool shown = false;
	bool loading = false;
	bool premiumRequired = false;
	mtpRequestId requestId = 0;
};

class Transcribes final {
public:
	explicit Transcribes(not_null<ApiWrap*> api);
	~Transcribes();

	struct Unit {
		int from = 0;
		int till = 0;
		int startMs = 0;
		int endMs = 0;
	};
	struct Entry {
		QString result;
		std::vector<Unit> units;
		uint64 transcriptionId = 0;
		bool shown = false;
		bool failed = false;
		bool toolong = false;
		bool pending = false;
		bool roundview = false;
		bool round = false;
		bool local = false;
		bool unrecognized = false;
		mtpRequestId requestId = 0;
	};

	void toggle(not_null<HistoryItem*> item);
	[[nodiscard]] const Entry &entry(not_null<HistoryItem*> item) const;
	[[nodiscard]] bool onDevice(not_null<HistoryItem*> item) const;
	[[nodiscard]] bool localSttEnabled(not_null<HistoryItem*> item) const;
	[[nodiscard]] bool localSttCompleted(not_null<HistoryItem*> item) const;

	void toggleSummary(not_null<HistoryItem*> item);
	[[nodiscard]] const SummaryEntry &summary(
		not_null<const HistoryItem*> item) const;
	void checkSummaryToTranslate(FullMsgId id);

	void apply(const MTPDupdateTranscribedAudio &update);

	[[nodiscard]] bool freeFor(not_null<HistoryItem*> item) const;
	[[nodiscard]] bool isRated(not_null<HistoryItem*> item) const;
	void rate(not_null<HistoryItem*> item, bool isGood);

	[[nodiscard]] bool trialsSupport();
	[[nodiscard]] TimeId trialsRefreshAt();
	[[nodiscard]] int trialsCount();
	[[nodiscard]] crl::time trialsMaxLengthMs() const;

private:
	void load(not_null<HistoryItem*> item);
	void transcribeLocally(not_null<HistoryItem*> item);
	void transcribeLocalHttp(not_null<HistoryItem*> item);
	void sendLocalHttpAudio(
		FullMsgId id,
		const QByteArray &bytes,
		const QString &filename);
	void finishLocalHttp(
		FullMsgId id,
		bool ok,
		const QString &textOrError);
	void loadLocalSttConfig();
	void loadLocalSttCache();
	void saveLocalSttCache() const;
	[[nodiscard]] static QString LocalCacheKey(FullMsgId id);
	void localFinished(FullMsgId id, Speech::TranscriptionResult result);
	void setOnDevice(bool onDevice);
	void forget(FullMsgId id);
	void requestResize(FullMsgId id);
	void summarize(not_null<HistoryItem*> item);

	const not_null<Main::Session*> _session;
	MTP::Sender _api;

	int _trialsCount = -1;
	std::optional<bool> _trialsSupport;
	TimeId _trialsRefreshAt = -1;

	struct LocalSttConfig {
		bool enabled = true;
		QString url = u"http://127.0.0.1:8765/transcribe"_q;
		QString healthUrl = u"http://127.0.0.1:8765/health"_q;
		int timeoutSec = 180;
		QString fieldName = u"file"_q;
	};

	LocalSttConfig _localSttConfig;
	bool _localSttConfigLoaded = false;
	mutable bool _localSttCacheLoaded = false;
	mutable base::flat_map<QString, QString> _localSttCache;
	mutable base::flat_map<FullMsgId, Entry> _map;
	base::flat_map<uint64, FullMsgId> _ids;
	std::unique_ptr<Speech::Transcriber> _local;
	std::unique_ptr<QNetworkAccessManager> _localHttp;
	base::flat_map<FullMsgId, rpl::lifetime> _localHttpDownloads;
	std::shared_ptr<bool> _localAlive = std::make_shared<bool>(true);
	FullMsgId _localId;
	bool _onDevice = false;

	base::flat_map<FullMsgId, SummaryEntry> _summaries;

};

} // namespace Api
