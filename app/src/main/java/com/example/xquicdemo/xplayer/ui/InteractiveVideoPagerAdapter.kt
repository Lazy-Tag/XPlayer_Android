package com.example.xquicdemo.xplayer.ui

import android.graphics.Color
import android.view.Gravity
import android.view.ViewGroup
import android.widget.FrameLayout
import android.widget.TextView
import androidx.media3.common.Player
import androidx.media3.ui.AspectRatioFrameLayout
import androidx.media3.ui.PlayerView
import androidx.recyclerview.widget.RecyclerView

/** Full-screen vertical pages sharing one decoder/player instance. */
class InteractiveVideoPagerAdapter(
    private val itemCountProvider: () -> Int,
    private val itemLabelProvider: (Int) -> String = { position -> "Video ${position + 1}" },
) : RecyclerView.Adapter<InteractiveVideoPagerAdapter.VideoPageHolder>() {

    private val boundHolders = mutableMapOf<Int, VideoPageHolder>()
    private var activePosition = 0
    private var sharedPlayer: Player? = null

    override fun getItemCount(): Int = itemCountProvider()

    override fun onCreateViewHolder(parent: ViewGroup, viewType: Int): VideoPageHolder {
        val context = parent.context
        val root = FrameLayout(context).apply {
            layoutParams = ViewGroup.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT,
            )
            setBackgroundColor(Color.BLACK)
        }
        val playerView = PlayerView(context).apply {
            layoutParams = FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT,
            )
            useController = false
            resizeMode = AspectRatioFrameLayout.RESIZE_MODE_FIT
            setShutterBackgroundColor(Color.BLACK)
            setKeepContentOnPlayerReset(false)
        }
        val pageLabel = TextView(context).apply {
            layoutParams = FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
                Gravity.CENTER,
            )
            setTextColor(Color.WHITE)
            setBackgroundColor(0x66000000)
            setPadding(18, 10, 18, 10)
        }
        root.addView(playerView)
        root.addView(pageLabel)
        return VideoPageHolder(root, playerView, pageLabel)
    }

    override fun onBindViewHolder(holder: VideoPageHolder, position: Int) {
        holder.pageLabel.text = itemLabelProvider(position)
        holder.pageLabel.visibility = if (position == activePosition) TextView.GONE else TextView.VISIBLE
        boundHolders[position] = holder
        bindPlayer(holder, position)
    }

    override fun onViewRecycled(holder: VideoPageHolder) {
        boundHolders.entries.removeAll { it.value === holder }
        holder.playerView.player = null
        super.onViewRecycled(holder)
    }

    fun setPlayer(player: Player?) {
        if (sharedPlayer === player) return
        boundHolders.values.forEach { it.playerView.player = null }
        sharedPlayer = player
        boundHolders[activePosition]?.playerView?.player = player
    }

    fun setActivePosition(position: Int) {
        if (activePosition == position) return
        val previous = activePosition
        activePosition = position
        boundHolders[previous]?.let { previousHolder ->
            previousHolder.playerView.player = null
            previousHolder.pageLabel.visibility = TextView.VISIBLE
        }
        boundHolders[position]?.let { currentHolder ->
            currentHolder.playerView.player = sharedPlayer
            currentHolder.pageLabel.visibility = TextView.GONE
        }
    }

    fun release() {
        boundHolders.values.forEach { it.playerView.player = null }
        boundHolders.clear()
        sharedPlayer = null
    }

    private fun bindPlayer(holder: VideoPageHolder, position: Int) {
        holder.playerView.player = if (position == activePosition) sharedPlayer else null
    }

    class VideoPageHolder(
        root: FrameLayout,
        val playerView: PlayerView,
        val pageLabel: TextView,
    ) : RecyclerView.ViewHolder(root)
}
