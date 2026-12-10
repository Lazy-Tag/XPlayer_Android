package com.example.xquicdemo.xplayer.experiment

import com.example.xquicdemo.xplayer.AlgorithmMode
import com.example.xquicdemo.xplayer.PlaybackMode

/** One blinded algorithm group within a selected-group test. */
data class RandomizedAlgorithmGroup(
    val testId: String,
    val seed: Int,
    val playbackMode: PlaybackMode,
    val algorithm: AlgorithmMode,
    /** One-based position in the randomized order. */
    val groupIndex: Int,
    val groupCount: Int,
    val randomizedAlgorithmOrder: List<AlgorithmMode>,
)

/**
 * Reproducible experiment plan for the algorithms selected on the home page.
 *
 * A test is identified by one [seed]. Every selected algorithm is run exactly
 * once with that same seed. The seed also determines the order, so a captured
 * test can be replayed without exposing the algorithm name in the participant
 * UI when subjective scoring is enabled.
 */
class RandomizedAlgorithmTestPlan private constructor(
    val testId: String,
    val seed: Int,
    val playbackMode: PlaybackMode,
    algorithmOrder: List<AlgorithmMode>,
) {
    companion object {
        const val GROUP_COUNT = 4

        private const val UINT_MASK = 0xffff_ffffL
        private const val ORDER_SEED_SALT = 0xa17e_57edL
        private const val LCG_MULTIPLIER = 1_664_525L
        private const val LCG_INCREMENT = 1_013_904_223L

        fun create(
            testId: String,
            seed: Int,
            playbackMode: PlaybackMode,
            selectedAlgorithms: Set<AlgorithmMode> = AlgorithmMode.values().toSet(),
        ): RandomizedAlgorithmTestPlan {
            require(testId.isNotBlank()) { "testId must not be blank" }
            require(seed >= 0) { "seed must be non-negative" }
            require(selectedAlgorithms.isNotEmpty()) {
                "at least one algorithm must be selected"
            }
            return RandomizedAlgorithmTestPlan(
                testId = testId,
                seed = seed,
                playbackMode = playbackMode,
                algorithmOrder = randomizedOrder(seed, selectedAlgorithms),
            )
        }

        private fun randomizedOrder(
            seed: Int,
            selectedAlgorithms: Set<AlgorithmMode>,
        ): List<AlgorithmMode> {
            val algorithms = AlgorithmMode.values()
                .filterTo(mutableListOf()) { it in selectedAlgorithms }
            check(algorithms.isNotEmpty() && algorithms.size <= GROUP_COUNT) {
                "the selected-group protocol contains an invalid algorithm set"
            }
            var state = ((seed.toLong() and UINT_MASK) xor ORDER_SEED_SALT) and UINT_MASK
            for (index in algorithms.lastIndex downTo 1) {
                state = (state * LCG_MULTIPLIER + LCG_INCREMENT) and UINT_MASK
                val swapIndex = (state % (index + 1).toLong()).toInt()
                val value = algorithms[index]
                algorithms[index] = algorithms[swapIndex]
                algorithms[swapIndex] = value
            }
            return algorithms.toList()
        }
    }

    val algorithmOrder: List<AlgorithmMode> = algorithmOrder.toList()
    var completedCount: Int = 0
        private set

    val groupCount: Int
        get() = algorithmOrder.size

    val isComplete: Boolean
        get() = completedCount == groupCount

    fun currentGroupOrNull(): RandomizedAlgorithmGroup? {
        if (isComplete) return null
        return RandomizedAlgorithmGroup(
            testId = testId,
            seed = seed,
            playbackMode = playbackMode,
            algorithm = algorithmOrder[completedCount],
            groupIndex = completedCount + 1,
            groupCount = groupCount,
            randomizedAlgorithmOrder = algorithmOrder,
        )
    }

    /** Marks the active group complete and returns the next group, if any. */
    fun completeCurrent(completedAlgorithm: AlgorithmMode): RandomizedAlgorithmGroup? {
        val current = checkNotNull(currentGroupOrNull()) { "all selected groups are complete" }
        require(current.algorithm == completedAlgorithm) {
            "completed algorithm does not match the active randomized group"
        }
        completedCount += 1
        return currentGroupOrNull()
    }
}

/**
 * A configurable campaign made of one or more selected-algorithm rounds.
 *
 * Every round receives a newly generated seed.  The same seed is then held
 * fixed for all selected algorithms in that round. Seeds are also kept unique
 * within one campaign so an accidental RNG collision cannot silently repeat
 * an experiment.
 */
class RandomizedAlgorithmTestCampaign private constructor(
    val campaignId: String,
    val totalRoundCount: Int,
    val playbackMode: PlaybackMode,
    selectedAlgorithms: Set<AlgorithmMode>,
    private val seedSource: () -> Int,
) {
    companion object {
        const val MIN_ROUND_COUNT = 1
        const val MAX_ROUND_COUNT = 100
        private const val MAX_SEED_ATTEMPTS = 256

        fun create(
            campaignId: String,
            totalRoundCount: Int,
            playbackMode: PlaybackMode,
            selectedAlgorithms: Set<AlgorithmMode> = AlgorithmMode.values().toSet(),
            seedSource: () -> Int,
        ): RandomizedAlgorithmTestCampaign {
            require(campaignId.isNotBlank()) { "campaignId must not be blank" }
            require(totalRoundCount in MIN_ROUND_COUNT..MAX_ROUND_COUNT) {
                "totalRoundCount must be in $MIN_ROUND_COUNT..$MAX_ROUND_COUNT"
            }
            require(selectedAlgorithms.isNotEmpty()) {
                "at least one algorithm must be selected"
            }
            return RandomizedAlgorithmTestCampaign(
                campaignId = campaignId,
                totalRoundCount = totalRoundCount,
                playbackMode = playbackMode,
                selectedAlgorithms = selectedAlgorithms,
                seedSource = seedSource,
            )
        }
    }

    val selectedAlgorithms: Set<AlgorithmMode> = selectedAlgorithms.toSet()
    private val usedSeeds = linkedSetOf<Int>()
    private var activePlan: RandomizedAlgorithmTestPlan? = createRoundPlan(1)

    var completedRoundCount: Int = 0
        private set

    val currentRoundIndex: Int
        get() = if (isComplete) totalRoundCount else completedRoundCount + 1

    val isComplete: Boolean
        get() = completedRoundCount == totalRoundCount

    fun currentPlanOrNull(): RandomizedAlgorithmTestPlan? = activePlan

    /**
     * Advances only after the exact active selected-group plan has completed.
     * Returns the next round plan, or null after the configured campaign ends.
     */
    fun completeCurrentRound(
        completedPlan: RandomizedAlgorithmTestPlan,
    ): RandomizedAlgorithmTestPlan? {
        val current = checkNotNull(activePlan) { "all configured rounds are complete" }
        require(current === completedPlan) { "completed plan is not the active round" }
        require(current.isComplete) { "all selected groups must finish before the next seed" }

        completedRoundCount += 1
        activePlan = if (isComplete) null else createRoundPlan(completedRoundCount + 1)
        return activePlan
    }

    private fun createRoundPlan(roundIndex: Int): RandomizedAlgorithmTestPlan =
        RandomizedAlgorithmTestPlan.create(
            testId = "$campaignId:r$roundIndex",
            seed = nextUniqueSeed(),
            playbackMode = playbackMode,
            selectedAlgorithms = selectedAlgorithms,
        )

    private fun nextUniqueSeed(): Int {
        repeat(MAX_SEED_ATTEMPTS) {
            val seed = seedSource()
            require(seed >= 0) { "generated seed must be non-negative" }
            if (usedSeeds.add(seed)) return seed
        }
        error("seed source did not produce a unique seed")
    }
}
