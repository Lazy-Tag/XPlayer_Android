package com.example.xquicdemo.xplayer.report

import org.json.JSONArray
import org.json.JSONObject

/** A validated, immutable selected-group round that is eligible for upload. */
internal class CompleteRoundReportBatch private constructor(
    val testId: String,
    private val encodedReports: List<String>,
) {
    val reportCount: Int
        get() = encodedReports.size

    val reportIds: List<String>
        get() = encodedReports.map { JSONObject(it).getString("reportId") }

    fun reports(): List<JSONObject> = encodedReports.map(::JSONObject)

    fun toEnvelope(batchId: String): JSONObject {
        require(batchId.isNotBlank()) { "batchId must not be blank" }
        return JSONObject().apply {
            put("schemaVersion", ENVELOPE_SCHEMA_VERSION)
            put("type", ENVELOPE_TYPE)
            put("batchId", batchId)
            put("testId", testId)
            put("reportCount", reportCount)
            put("reports", JSONArray().apply {
                encodedReports.forEach { put(JSONObject(it)) }
            })
        }
    }

    companion object {
        const val MIN_REPORT_COUNT = 1
        const val REQUIRED_REPORT_COUNT = 4
        private const val ENVELOPE_SCHEMA_VERSION = 1
        private const val ENVELOPE_TYPE = "xplayer_complete_round"

        fun create(reports: List<JSONObject>): CompleteRoundReportBatch {
            require(reports.isNotEmpty()) {
                "a complete round must contain at least one report"
            }
            val copies = reports.map { JSONObject(it.toString()) }
            val identities = copies.map(::reportIdentity)
            val first = identities.first()
            val requiredReportCount = first.groupCount
            require(requiredReportCount in MIN_REPORT_COUNT..REQUIRED_REPORT_COUNT &&
                reports.size == requiredReportCount
            ) {
                "a complete round must contain its declared selected groups"
            }
            require(identities.all { it.testId == first.testId }) {
                "all reports in a round must share one testId"
            }
            require(identities.all { it.groupCount == requiredReportCount }) {
                "every report must declare the same selected-group count"
            }
            require(identities.map { it.groupIndex }.sorted() ==
                (1..requiredReportCount).toList()
            ) {
                "a complete round must contain every selected group index exactly once"
            }
            require(identities.all {
                it.algorithmOrder == first.algorithmOrder &&
                    it.seed == first.seed &&
                    it.mode == first.mode &&
                    it.subjectiveRatingEnabled == first.subjectiveRatingEnabled
            }) {
                "all reports in a round must share order, seed, mode, and rating policy"
            }
            require(first.algorithmOrder.size == requiredReportCount &&
                first.algorithmOrder.distinct().size == requiredReportCount &&
                first.algorithmOrder.all { it in SUPPORTED_ALGORITHMS }
            ) {
                "the randomized algorithm order must contain selected algorithms once"
            }
            require(identities.all {
                first.algorithmOrder[it.groupIndex - 1] == it.algorithm
            }) {
                "each report algorithm must match its randomized group index"
            }
            require(identities.map { it.algorithm }.toSet() == first.algorithmOrder.toSet()) {
                "a complete round must contain every randomized algorithm exactly once"
            }
            require(identities.map { it.reportId }.distinct().size == requiredReportCount) {
                "reportIds in a complete round must be unique"
            }
            val sorted = copies.zip(identities)
                .sortedBy { (_, identity) -> identity.groupIndex }
                .map { (report, _) -> report.toString() }
            return CompleteRoundReportBatch(first.testId, sorted)
        }

        fun fromEnvelope(envelope: JSONObject): CompleteRoundReportBatch {
            require(envelope.optInt("schemaVersion", -1) == ENVELOPE_SCHEMA_VERSION) {
                "unsupported complete-round envelope schema"
            }
            require(envelope.optString("type") == ENVELOPE_TYPE) {
                "invalid complete-round envelope type"
            }
            val reportsJson = envelope.optJSONArray("reports")
                ?: throw IllegalArgumentException("complete-round envelope has no reports")
            val reports = List(reportsJson.length()) { index ->
                reportsJson.optJSONObject(index)
                    ?: throw IllegalArgumentException("complete-round report $index is invalid")
            }
            val batch = create(reports)
            require(envelope.optString("testId") == batch.testId &&
                envelope.optInt("reportCount", -1) == batch.reportCount
            ) {
                "complete-round envelope metadata does not match its reports"
            }
            require(envelope.optString("batchId").isNotBlank()) {
                "complete-round envelope has no batchId"
            }
            return batch
        }
    }
}

/** Result of adding one naturally completed group to the current round. */
internal sealed class RoundReportStageResult {
    data class Pending(val testId: String, val stagedCount: Int) : RoundReportStageResult()
    data class Complete(val batch: CompleteRoundReportBatch) : RoundReportStageResult()
}

internal data class DiscardedRoundReports(
    val testId: String,
    val reportCount: Int,
    val requiredReportCount: Int,
)

/**
 * Keeps incomplete rounds in memory only.
 *
 * Reports before the final selected group are retained in memory. The final
 * report is deliberately not committed to this accumulator: the caller must
 * first atomically persist the returned [CompleteRoundReportBatch], then call
 * [commit]. This makes a failed outbox write safely retryable.
 */
internal class FourGroupReportAccumulator {
    private val encodedReports = mutableListOf<String>()
    private var activeIdentity: RoundReportIdentity? = null

    val stagedCount: Int
        get() = encodedReports.size

    fun stage(report: JSONObject): RoundReportStageResult {
        val copy = JSONObject(report.toString())
        val identity = reportIdentity(copy)
        val expectedIndex = encodedReports.size + 1
        require(identity.groupIndex == expectedIndex) {
            "expected randomized group $expectedIndex, got ${identity.groupIndex}"
        }
        val first = activeIdentity
        if (first == null) {
            activeIdentity = identity
        } else {
            require(identity.sameRoundAs(first)) {
                "report does not belong to the active incomplete round"
            }
        }
        require(encodedReports.none {
            reportIdentity(JSONObject(it)).reportId == identity.reportId
        }) {
            "duplicate reportId in the active round"
        }

        val candidate = encodedReports.map(::JSONObject) + copy
        return if (candidate.size < identity.groupCount) {
            encodedReports += copy.toString()
            RoundReportStageResult.Pending(identity.testId, encodedReports.size)
        } else {
            RoundReportStageResult.Complete(CompleteRoundReportBatch.create(candidate))
        }
    }

    fun commit(batch: CompleteRoundReportBatch) {
        val first = checkNotNull(activeIdentity) { "there is no active round to commit" }
        val stagedReportIds = encodedReports.map {
            reportIdentity(JSONObject(it)).reportId
        }
        require(first.testId == batch.testId &&
            encodedReports.size == batch.reportCount - 1 &&
            batch.reportIds.take(stagedReportIds.size) == stagedReportIds
        ) {
            "complete batch does not match the staged round"
        }
        clear()
    }

    fun discard(): DiscardedRoundReports? {
        val first = activeIdentity ?: return null
        val discarded = DiscardedRoundReports(
            testId = first.testId,
            reportCount = encodedReports.size,
            requiredReportCount = first.groupCount,
        )
        clear()
        return discarded
    }

    private fun clear() {
        encodedReports.clear()
        activeIdentity = null
    }
}

private data class RoundReportIdentity(
    val reportId: String,
    val testId: String,
    val groupIndex: Int,
    val groupCount: Int,
    val algorithmOrder: List<String>,
    val algorithm: String,
    val seed: Int,
    val mode: String,
    val subjectiveRatingEnabled: Boolean,
) {
    fun sameRoundAs(other: RoundReportIdentity): Boolean =
        testId == other.testId &&
            groupCount == other.groupCount &&
            algorithmOrder == other.algorithmOrder &&
            seed == other.seed &&
            mode == other.mode &&
            subjectiveRatingEnabled == other.subjectiveRatingEnabled
}

private fun reportIdentity(report: JSONObject): RoundReportIdentity {
    require(report.optInt("schemaVersion", -1) == 2 &&
        report.optString("type") == "xplayer_experience"
    ) {
        "only XPlayer experience report schema 2 can enter a round batch"
    }
    val reportId = report.optString("reportId")
    val testId = report.optString("testId")
    require(reportId.isNotBlank() && testId.isNotBlank()) {
        "reportId and testId must not be blank"
    }
    val groupIndex = report.optInt("testGroupIndex", -1)
    val groupCount = report.optInt("testGroupCount", -1)
    require(groupCount in CompleteRoundReportBatch.MIN_REPORT_COUNT..
        CompleteRoundReportBatch.REQUIRED_REPORT_COUNT &&
        groupIndex in 1..groupCount
    ) {
        "report has an invalid selected-group identity"
    }
    val orderJson = report.optJSONArray("randomizedAlgorithmOrder")
        ?: throw IllegalArgumentException("report has no randomized algorithm order")
    val order = List(orderJson.length()) { index -> orderJson.optString(index) }
    require(order.size == groupCount && order.distinct().size == groupCount &&
        order.all { it in SUPPORTED_ALGORITHMS }
    ) {
        "report has an invalid selected algorithm order"
    }
    val config = report.optJSONObject("config")
        ?: throw IllegalArgumentException("report has no config")
    val algorithm = config.optString("algorithm")
    val mode = config.optString("mode")
    require(algorithm.isNotBlank() && mode.isNotBlank()) {
        "report algorithm and mode must not be blank"
    }
    return RoundReportIdentity(
        reportId = reportId,
        testId = testId,
        groupIndex = groupIndex,
        groupCount = groupCount,
        algorithmOrder = order,
        algorithm = algorithm,
        seed = config.getInt("seed"),
        mode = mode,
        subjectiveRatingEnabled = report.getBoolean("subjectiveRatingEnabled"),
    )
}

private val SUPPORTED_ALGORITHMS = setOf("dashlet", "deload", "gamora", "amphi")
