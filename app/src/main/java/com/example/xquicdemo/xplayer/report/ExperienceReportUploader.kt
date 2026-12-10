package com.example.xquicdemo.xplayer.report

import android.content.Context
import android.util.Log
import com.example.xquicdemo.xplayer.diagnostics.XPlayerDiagnosticLog
import com.example.xquicdemo.xplayer.diagnostics.XPlayerLogTags
import okhttp3.MediaType.Companion.toMediaType
import okhttp3.HttpUrl.Companion.toHttpUrlOrNull
import okhttp3.OkHttpClient
import okhttp3.Request
import okhttp3.RequestBody.Companion.toRequestBody
import org.json.JSONObject
import java.io.File
import java.io.FileOutputStream
import java.io.IOException
import java.util.concurrent.Executors
import java.util.concurrent.ScheduledExecutorService
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.UUID
import kotlin.math.min

/**
 * App-private, at-least-once outbox for complete selected-group rounds.
 * Incomplete rounds never reach this class. Reset/Activity destruction does
 * not clear already committed complete-round files. The server's reportId
 * idempotency makes a retry after an ambiguous timeout safe.
 */
class ExperienceReportUploader private constructor(
    context: Context,
    endpoint: String,
) {
    private val endpointText = endpoint
    private val endpointUrl = requireNotNull(endpoint.toHttpUrlOrNull()) {
        "xplayer report endpoint must be an absolute HTTP(S) URL"
    }
    private val pendingDir = File(context.filesDir, "xplayer-reports/pending")
    private val deadDir = File(context.filesDir, "xplayer-reports/dead")
    private val executor: ScheduledExecutorService = Executors.newSingleThreadScheduledExecutor {
        Thread(it, "XPlayerReportOutbox").apply { isDaemon = true }
    }
    private val statisticsExecutor = Executors.newSingleThreadExecutor {
        Thread(it, "XPlayerRemoteReportStatistics").apply { isDaemon = true }
    }
    private val draining = AtomicBoolean(false)
    private var retryDelayMs = INITIAL_RETRY_MS
    private val client = OkHttpClient.Builder()
        .connectTimeout(5, TimeUnit.SECONDS)
        .readTimeout(5, TimeUnit.SECONDS)
        .writeTimeout(5, TimeUnit.SECONDS)
        .retryOnConnectionFailure(true)
        .build()

    init {
        pendingDir.mkdirs()
        deadDir.mkdirs()
    }

    /** Atomically publishes one fully completed selected-group round to the outbox. */
    @Synchronized
    internal fun enqueueCompleteRound(batch: CompleteRoundReportBatch) {
        persistCompleteRound(batch, UUID.randomUUID().toString())
        drainSoon(0L)
    }

    @Synchronized
    private fun persistCompleteRound(batch: CompleteRoundReportBatch, batchId: String) {
        require(batch.reportCount in CompleteRoundReportBatch.MIN_REPORT_COUNT..
            CompleteRoundReportBatch.REQUIRED_REPORT_COUNT
        )
        batch.reports().forEach { report ->
            val reportId = report.optString("reportId")
            require(SAFE_REPORT_ID.matches(reportId)) { "reportId is missing or invalid" }
            require(report.toString().toByteArray(Charsets.UTF_8).size <= MAX_REPORT_BYTES) {
                "report exceeds $MAX_REPORT_BYTES bytes"
            }
        }
        val bytes = batch.toEnvelope(batchId).toString().toByteArray(Charsets.UTF_8)
        require(bytes.size <= MAX_BATCH_BYTES) {
            "complete round exceeds $MAX_BATCH_BYTES bytes"
        }
        val destination = File(pendingDir, "$batchId$BATCH_SUFFIX")
        if (destination.exists()) {
            val existingBatch = CompleteRoundReportBatch.fromEnvelope(
                JSONObject(destination.readText(Charsets.UTF_8)),
            )
            check(existingBatch.testId == batch.testId &&
                existingBatch.reportIds == batch.reportIds
            ) {
                "existing complete-round batch does not match the requested batch"
            }
            return
        }
        val existing = pendingDir.listFiles { file ->
            file.isFile && file.name.endsWith(BATCH_SUFFIX)
        }.orEmpty()
        val queuedBytes = existing.sumOf(File::length)
        val queuedReports = existing.sumOf(::queuedReportCount)
        check(queuedReports <= MAX_PENDING_REPORTS - batch.reportCount &&
            queuedBytes <= MAX_PENDING_BYTES - bytes.size.toLong()
        ) {
            "experience report outbox is full; upload pending reports first"
        }
        val temporary = File(pendingDir, ".$batchId-${System.nanoTime()}.tmp")
        try {
            FileOutputStream(temporary).use { output ->
                output.write(bytes)
                output.fd.sync()
            }
            check(temporary.renameTo(destination)) { "cannot commit complete round to outbox" }
        } finally {
            if (temporary.exists()) temporary.delete()
        }
        Log.i(
            XPlayerLogTags.BRIDGE,
            XPlayerDiagnosticLog.event(
                "experience_report_round_queued",
                "batchId" to batchId,
                "testId" to batch.testId,
                "reportCount" to batch.reportCount,
                "bytes" to bytes.size,
            ),
        )
    }

    fun retryPending() = drainSoon(0L)

    /** Fetches server-side run averages without blocking upload or UI threads. */
    fun readRemoteAlgorithmStatistics(
        timeRange: RemoteReportStatisticsTimeRange,
        callback: (Result<RemoteAlgorithmStatisticsSnapshot>) -> Unit,
    ) {
        statisticsExecutor.execute {
            callback(runCatching { requestRemoteAlgorithmStatistics(timeRange) })
        }
    }

    private fun requestRemoteAlgorithmStatistics(
        timeRange: RemoteReportStatisticsTimeRange,
    ): RemoteAlgorithmStatisticsSnapshot {
        val resolved = timeRange.resolve(System.currentTimeMillis())
        val url = endpointUrl.newBuilder()
            .query(null)
            .fragment(null)
            .addPathSegment("statistics")
            .apply {
                resolved?.let { window ->
                    addQueryParameter("fromMs", window.fromMs.toString())
                    addQueryParameter("toMs", window.toMs.toString())
                }
            }
            .build()
        val request = Request.Builder()
            .url(url)
            .header("Accept", "application/json")
            .get()
            .build()
        client.newCall(request).execute().use { response ->
            if (!response.isSuccessful) {
                throw IOException("statistics request failed with HTTP ${response.code}")
            }
            val body = response.body ?: throw IOException("statistics response has no body")
            val bytes = body.bytes()
            if (bytes.isEmpty() || bytes.size > MAX_STATISTICS_RESPONSE_BYTES) {
                throw IOException("statistics response size is invalid")
            }
            val snapshot = RemoteAlgorithmStatisticsParser.parse(
                JSONObject(bytes.toString(Charsets.UTF_8)),
            )
            check(snapshot.fromMs == resolved?.fromMs && snapshot.toMs == resolved?.toMs) {
                "statistics response range does not match the request"
            }
            return snapshot
        }
    }

    private fun drainSoon(delayMs: Long) {
        executor.schedule({ drain() }, delayMs.coerceAtLeast(0L), TimeUnit.MILLISECONDS)
    }

    private fun drain() {
        if (!draining.compareAndSet(false, true)) return
        var retryNeeded = false
        try {
            runCatching { migrateLegacyStandaloneReports() }.onFailure { error ->
                Log.e(
                    XPlayerLogTags.BRIDGE,
                    "event=experience_report_legacy_migration_failed",
                    error,
                )
            }
            val files = pendingDir.listFiles { file ->
                file.isFile && file.name.endsWith(BATCH_SUFFIX)
            }
                ?.sortedBy(File::getName)
                .orEmpty()
            for (file in files) {
                when (post(file)) {
                    UploadResult.SUCCESS -> {
                        if (!file.delete()) {
                            Log.w(XPlayerLogTags.BRIDGE, "event=experience_report_delete_failed")
                        }
                        retryDelayMs = INITIAL_RETRY_MS
                    }
                    UploadResult.PERMANENT_FAILURE -> moveToDead(file)
                    UploadResult.RETRY -> {
                        retryNeeded = true
                        break
                    }
                }
            }
        } finally {
            draining.set(false)
        }
        if (retryNeeded) {
            val delay = retryDelayMs
            retryDelayMs = min(MAX_RETRY_MS, retryDelayMs * 2)
            drainSoon(delay)
        }
    }

    private fun post(file: File): UploadResult {
        val bytes = runCatching { file.readBytes() }.getOrElse { error ->
            Log.e(XPlayerLogTags.BRIDGE, "event=experience_report_read_failed", error)
            return UploadResult.PERMANENT_FAILURE
        }
        return postCompleteRound(bytes)
    }

    private fun postCompleteRound(bytes: ByteArray): UploadResult {
        if (bytes.isEmpty() || bytes.size > MAX_BATCH_BYTES) {
            return UploadResult.PERMANENT_FAILURE
        }
        val batch = runCatching {
            CompleteRoundReportBatch.fromEnvelope(JSONObject(bytes.toString(Charsets.UTF_8)))
        }.getOrElse { error ->
            Log.e(XPlayerLogTags.BRIDGE, "event=experience_report_round_invalid", error)
            return UploadResult.PERMANENT_FAILURE
        }
        for (report in batch.reports()) {
            val reportId = report.optString("reportId")
            val reportBytes = report.toString().toByteArray(Charsets.UTF_8)
            if (!SAFE_REPORT_ID.matches(reportId) || reportBytes.size > MAX_REPORT_BYTES) {
                return UploadResult.PERMANENT_FAILURE
            }
            when (val result = postReport(reportId, reportBytes)) {
                UploadResult.SUCCESS -> Unit
                else -> return result
            }
        }
        Log.i(
            XPlayerLogTags.BRIDGE,
            XPlayerDiagnosticLog.event(
                "experience_report_round_uploaded",
                "testId" to batch.testId,
                "reportCount" to batch.reportCount,
            ),
        )
        return UploadResult.SUCCESS
    }

    private fun postReport(reportId: String, bytes: ByteArray): UploadResult {
        return try {
            val request = Request.Builder()
                .url(endpointUrl)
                .header("Idempotency-Key", reportId)
                .post(bytes.toRequestBody(JSON_MEDIA_TYPE))
                .build()
            client.newCall(request).execute().use { response ->
                val result = when {
                    response.isSuccessful -> UploadResult.SUCCESS
                    response.code == 408 || response.code == 429 || response.code >= 500 ->
                        UploadResult.RETRY
                    else -> UploadResult.PERMANENT_FAILURE
                }
                Log.i(
                    XPlayerLogTags.BRIDGE,
                    XPlayerDiagnosticLog.event(
                        "experience_report_upload",
                        "reportId" to reportId,
                        "status" to response.code,
                        "result" to result.name,
                    ),
                )
                result
            }
        } catch (error: Throwable) {
            Log.w(
                XPlayerLogTags.BRIDGE,
                XPlayerDiagnosticLog.event(
                    "experience_report_upload_retry",
                    "reportId" to reportId,
                    "error" to XPlayerDiagnosticLog.throwable(error),
                ),
            )
            UploadResult.RETRY
        }
    }

    private fun queuedReportCount(file: File): Int {
        return runCatching {
            val envelope = JSONObject(file.readText(Charsets.UTF_8))
            CompleteRoundReportBatch.fromEnvelope(envelope).reportCount
        }.getOrDefault(CompleteRoundReportBatch.REQUIRED_REPORT_COUNT)
    }

    /**
     * Upgrades the pre-batching flat outbox without leaking partial rounds.
     * Complete selected-report sets become one atomic envelope; incomplete or
     * malformed sets are deliberately deleted under the new experiment rule.
     */
    private fun migrateLegacyStandaloneReports() {
        val legacyFiles = pendingDir.listFiles { file ->
            file.isFile && file.name.endsWith(".json") && !file.name.endsWith(BATCH_SUFFIX)
        }.orEmpty()
        if (legacyFiles.isEmpty()) return

        val valid = mutableListOf<Pair<File, JSONObject>>()
        legacyFiles.forEach { file ->
            val report = runCatching {
                val bytes = file.readBytes()
                require(bytes.isNotEmpty() && bytes.size <= MAX_REPORT_BYTES)
                JSONObject(bytes.toString(Charsets.UTF_8))
            }.getOrNull()
            if (report == null || report.optString("testId").isBlank()) {
                discardLegacyFiles(listOf(file), "invalid_or_unscoped")
            } else {
                valid += file to report
            }
        }

        valid.groupBy { (_, report) -> report.optString("testId") }
            .forEach { (testId, entries) ->
                val batch = runCatching {
                    CompleteRoundReportBatch.create(entries.map { it.second })
                }.getOrNull()
                if (batch == null) {
                    discardLegacyFiles(entries.map { it.first }, "incomplete_round")
                    return@forEach
                }
                val identity = buildString {
                    append(testId)
                    batch.reportIds.sorted().forEach { append(':').append(it) }
                }
                val batchId = "legacy-${UUID.nameUUIDFromBytes(identity.toByteArray(Charsets.UTF_8))}"
                val migrated = runCatching { persistCompleteRound(batch, batchId) }
                if (migrated.isSuccess) {
                    entries.forEach { (file, _) ->
                        if (!file.delete()) {
                            Log.w(
                                XPlayerLogTags.BRIDGE,
                                "event=experience_report_legacy_delete_failed",
                            )
                        }
                    }
                    Log.i(
                        XPlayerLogTags.BRIDGE,
                        XPlayerDiagnosticLog.event(
                            "experience_report_legacy_round_migrated",
                            "testId" to testId,
                            "reportCount" to batch.reportCount,
                        ),
                    )
                } else {
                    Log.e(
                        XPlayerLogTags.BRIDGE,
                        "event=experience_report_legacy_migration_failed",
                        migrated.exceptionOrNull(),
                    )
                }
            }
    }

    private fun discardLegacyFiles(files: List<File>, reason: String) {
        var discarded = 0
        files.forEach { file -> if (file.delete()) discarded += 1 }
        Log.w(
            XPlayerLogTags.BRIDGE,
            XPlayerDiagnosticLog.event(
                "experience_report_legacy_discarded",
                "reason" to reason,
                "reportCount" to discarded,
            ),
        )
    }

    private fun moveToDead(file: File) {
        deadDir.mkdirs()
        val destination = File(deadDir, file.name)
        if (destination.exists()) destination.delete()
        if (!file.renameTo(destination)) {
            Log.w(XPlayerLogTags.BRIDGE, "event=experience_report_dead_letter_failed")
        }
    }

    private enum class UploadResult { SUCCESS, RETRY, PERMANENT_FAILURE }

    companion object {
        private const val MAX_REPORT_BYTES = 1024 * 1024
        private const val MAX_BATCH_BYTES =
            CompleteRoundReportBatch.REQUIRED_REPORT_COUNT * MAX_REPORT_BYTES + 64 * 1024
        private const val MAX_STATISTICS_RESPONSE_BYTES = 64 * 1024
        private const val MAX_PENDING_REPORTS = 512
        private const val MAX_PENDING_BYTES = 64L * 1024L * 1024L
        private const val INITIAL_RETRY_MS = 1_000L
        private const val MAX_RETRY_MS = 5 * 60_000L
        private const val BATCH_SUFFIX = ".round.json"
        private val SAFE_REPORT_ID = Regex("^[A-Za-z0-9._:-]{1,128}$")
        private val JSON_MEDIA_TYPE = "application/json; charset=utf-8".toMediaType()

        @Volatile
        private var instance: ExperienceReportUploader? = null

        fun get(context: Context, endpoint: String): ExperienceReportUploader = synchronized(this) {
            instance?.let { existing ->
                require(existing.endpointText == endpoint) {
                    "XPlayer report endpoint cannot change within one app process"
                }
                return@synchronized existing
            }
            ExperienceReportUploader(context.applicationContext, endpoint)
                .also { instance = it }
        }
    }
}
