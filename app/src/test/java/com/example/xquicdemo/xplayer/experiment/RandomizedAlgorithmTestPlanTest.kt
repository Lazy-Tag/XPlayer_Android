package com.example.xquicdemo.xplayer.experiment

import com.example.xquicdemo.xplayer.AlgorithmMode
import com.example.xquicdemo.xplayer.PlaybackMode
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertThrows
import org.junit.Assert.assertTrue
import org.junit.Test
import java.util.ArrayDeque

class RandomizedAlgorithmTestPlanTest {
    @Test
    fun oneSeedProducesOneReproduciblePermutationOfAllFourAlgorithms() {
        val first = RandomizedAlgorithmTestPlan.create(
            testId = "test-a",
            seed = 42,
            playbackMode = PlaybackMode.SEEDED_SIMULATION,
        )
        val repeated = RandomizedAlgorithmTestPlan.create(
            testId = "test-b",
            seed = 42,
            playbackMode = PlaybackMode.SEEDED_SIMULATION,
        )

        assertEquals(first.algorithmOrder, repeated.algorithmOrder)
        assertEquals(4, first.algorithmOrder.size)
        assertEquals(AlgorithmMode.values().toSet(), first.algorithmOrder.toSet())
    }

    @Test
    fun completingGroupsVisitsEveryAlgorithmOnceAndAdvancesProgress() {
        val plan = RandomizedAlgorithmTestPlan.create(
            testId = "test-progress",
            seed = 283_310_453,
            playbackMode = PlaybackMode.INTERACTIVE_PLAYER,
        )
        val visited = mutableListOf<AlgorithmMode>()

        while (!plan.isComplete) {
            val current = checkNotNull(plan.currentGroupOrNull())
            assertEquals(visited.size + 1, current.groupIndex)
            assertEquals(4, current.groupCount)
            assertEquals("test-progress", current.testId)
            assertEquals(283_310_453, current.seed)
            assertEquals(PlaybackMode.INTERACTIVE_PLAYER, current.playbackMode)
            visited += current.algorithm
            plan.completeCurrent(current.algorithm)
            assertEquals(visited.size, plan.completedCount)
        }

        assertEquals(plan.algorithmOrder, visited)
        assertEquals(4, visited.distinct().size)
        assertTrue(plan.isComplete)
        assertNull(plan.currentGroupOrNull())
    }

    @Test
    fun selectedAlgorithmsAreTheOnlyGroupsInEveryRound() {
        val selected = setOf(AlgorithmMode.DASHLET, AlgorithmMode.AMPHI)
        val campaign = RandomizedAlgorithmTestCampaign.create(
            campaignId = "campaign-selected",
            totalRoundCount = 2,
            playbackMode = PlaybackMode.SEEDED_SIMULATION,
            selectedAlgorithms = selected,
            seedSource = ArrayDeque(listOf(101, 202))::removeFirst,
        )

        repeat(2) {
            val plan = checkNotNull(campaign.currentPlanOrNull())
            assertEquals(2, plan.groupCount)
            assertEquals(selected, plan.algorithmOrder.toSet())
            while (!plan.isComplete) {
                val group = checkNotNull(plan.currentGroupOrNull())
                assertEquals(2, group.groupCount)
                assertTrue(group.algorithm in selected)
                plan.completeCurrent(group.algorithm)
            }
            campaign.completeCurrentRound(plan)
        }
        assertTrue(campaign.isComplete)
    }

    @Test
    fun amphiOnlyPlanContainsExactlyOneGroup() {
        val plan = RandomizedAlgorithmTestPlan.create(
            testId = "amphi-only",
            seed = 42,
            playbackMode = PlaybackMode.INTERACTIVE_PLAYER,
            selectedAlgorithms = setOf(AlgorithmMode.AMPHI),
        )

        val group = checkNotNull(plan.currentGroupOrNull())
        assertEquals(AlgorithmMode.AMPHI, group.algorithm)
        assertEquals(1, group.groupCount)
        assertNull(plan.completeCurrent(AlgorithmMode.AMPHI))
        assertTrue(plan.isComplete)
    }

    @Test
    fun wrongOrDuplicateCompletionCannotSkipAGroup() {
        val plan = RandomizedAlgorithmTestPlan.create(
            testId = "test-guard",
            seed = 0,
            playbackMode = PlaybackMode.SEEDED_SIMULATION,
        )
        val current = checkNotNull(plan.currentGroupOrNull())
        val wrong = AlgorithmMode.values().first { it != current.algorithm }

        assertThrows(IllegalArgumentException::class.java) {
            plan.completeCurrent(wrong)
        }
        assertEquals(0, plan.completedCount)
        assertFalse(plan.isComplete)

        repeat(4) {
            val active = checkNotNull(plan.currentGroupOrNull())
            plan.completeCurrent(active.algorithm)
        }
        assertThrows(IllegalStateException::class.java) {
            plan.completeCurrent(current.algorithm)
        }
    }

    @Test
    fun campaignRunsEveryRoundWithOneFreshSeedSharedByFourAlgorithms() {
        val generatedSeeds = ArrayDeque(listOf(17, 17, 29, 41))
        val campaign = RandomizedAlgorithmTestCampaign.create(
            campaignId = "campaign-a",
            totalRoundCount = 3,
            playbackMode = PlaybackMode.SEEDED_SIMULATION,
            seedSource = { generatedSeeds.removeFirst() },
        )

        val observedSeeds = mutableListOf<Int>()
        repeat(3) { index ->
            val plan = checkNotNull(campaign.currentPlanOrNull())
            assertEquals(index + 1, campaign.currentRoundIndex)
            assertEquals("campaign-a:r${index + 1}", plan.testId)
            observedSeeds += plan.seed

            val groupSeeds = mutableSetOf<Int>()
            val visited = mutableSetOf<AlgorithmMode>()
            while (!plan.isComplete) {
                val group = checkNotNull(plan.currentGroupOrNull())
                groupSeeds += group.seed
                visited += group.algorithm
                plan.completeCurrent(group.algorithm)
            }
            assertEquals(setOf(plan.seed), groupSeeds)
            assertEquals(AlgorithmMode.values().toSet(), visited)
            campaign.completeCurrentRound(plan)
            assertEquals(index + 1, campaign.completedRoundCount)
        }

        // The duplicate second draw is rejected, so each round is distinct.
        assertEquals(listOf(17, 29, 41), observedSeeds)
        assertTrue(campaign.isComplete)
        assertNull(campaign.currentPlanOrNull())
    }

    @Test
    fun campaignCannotAdvanceBeforeAllFourGroupsOrBeyondConfiguredRounds() {
        val campaign = RandomizedAlgorithmTestCampaign.create(
            campaignId = "campaign-guard",
            totalRoundCount = 1,
            playbackMode = PlaybackMode.INTERACTIVE_PLAYER,
            seedSource = { 7 },
        )
        val plan = checkNotNull(campaign.currentPlanOrNull())

        assertThrows(IllegalArgumentException::class.java) {
            campaign.completeCurrentRound(plan)
        }
        repeat(RandomizedAlgorithmTestPlan.GROUP_COUNT) {
            val group = checkNotNull(plan.currentGroupOrNull())
            plan.completeCurrent(group.algorithm)
        }
        assertNull(campaign.completeCurrentRound(plan))
        assertThrows(IllegalStateException::class.java) {
            campaign.completeCurrentRound(plan)
        }
    }

    @Test
    fun campaignRejectsUnsafeRoundCountsAndInvalidGeneratedSeeds() {
        assertThrows(IllegalArgumentException::class.java) {
            RandomizedAlgorithmTestCampaign.create(
                campaignId = "no-algorithm",
                totalRoundCount = 1,
                playbackMode = PlaybackMode.SEEDED_SIMULATION,
                selectedAlgorithms = emptySet(),
                seedSource = { 1 },
            )
        }
        assertThrows(IllegalArgumentException::class.java) {
            RandomizedAlgorithmTestCampaign.create(
                campaignId = "too-small",
                totalRoundCount = 0,
                playbackMode = PlaybackMode.SEEDED_SIMULATION,
                seedSource = { 1 },
            )
        }
        assertThrows(IllegalArgumentException::class.java) {
            RandomizedAlgorithmTestCampaign.create(
                campaignId = "too-large",
                totalRoundCount = RandomizedAlgorithmTestCampaign.MAX_ROUND_COUNT + 1,
                playbackMode = PlaybackMode.SEEDED_SIMULATION,
                seedSource = { 1 },
            )
        }
        assertThrows(IllegalArgumentException::class.java) {
            RandomizedAlgorithmTestCampaign.create(
                campaignId = "bad-seed",
                totalRoundCount = 1,
                playbackMode = PlaybackMode.SEEDED_SIMULATION,
                seedSource = { -1 },
            )
        }
    }
}
