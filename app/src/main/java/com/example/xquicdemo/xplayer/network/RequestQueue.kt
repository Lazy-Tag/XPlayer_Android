package com.example.xquicdemo.xplayer.network

data class RequestState(
    val videoIndex: Int,
    val chunkIndex: Int,   // 0-based
    var repIndex: Int = -1,
    var requestSize: Long = 0L,
    var duration: Double = 0.0
)

/**
 * Ring-buffer queue, semantics close to your C xqc_request_queue_t
 */
class RequestQueue(capacity: Int) {
    private var cap: Int = maxOf(1, capacity)
    private var data: Array<RequestState?> = arrayOfNulls(this.cap)
    private var head: Int = 0
    private var tail: Int = 0
    private var size: Int = 0

    @Synchronized fun init(capacity: Int) {
        cap = maxOf(1, capacity)
        data = arrayOfNulls(cap)
        head = 0
        tail = 0
        size = 0
    }

    @Synchronized fun destroy() {
        data = arrayOfNulls(1)
        cap = 1
        head = 0
        tail = 0
        size = 0
    }

    @Synchronized fun clear() {
        head = 0
        tail = 0
        size = 0
        // 可选：不清 data 也行；为了 debug 清一下
        for (i in data.indices) data[i] = null
    }

    @Synchronized fun isEmpty(): Boolean = (size == 0)
    @Synchronized fun isFull(): Boolean = (size >= cap)
    @Synchronized fun getSize(): Int = size
    @Synchronized fun getCapacity(): Int = cap

    @Synchronized fun enqueue(x: RequestState): Boolean {
        if (size >= cap) return false
        data[tail] = x
        tail = (tail + 1) % cap
        size++
        return true
    }

    @Synchronized fun front(): RequestState? {
        if (size <= 0) return null
        return data[head]
    }

    /**
     * dequeue; if out != null, return it; else just pop.
     */
    @Synchronized fun dequeue(): RequestState? {
        if (size <= 0) return null
        val v = data[head]
        data[head] = null
        head = (head + 1) % cap
        size--
        return v
    }

    @Synchronized fun peekAt(i: Int): RequestState? {
        if (i < 0 || i >= size) return null
        val idx = (head + i) % cap
        return data[idx]
    }

    @Synchronized fun swapHeadWith(posInQueue: Int) {
        if (posInQueue <= 0 || posInQueue >= size) return
        val idx = (head + posInQueue) % cap
        val a = data[head]
        data[head] = data[idx]
        data[idx] = a
    }

    @Synchronized fun dump(tag: String, log: (String) -> Unit) {
        log("[$tag] request_queue size=$size cap=$cap head=$head tail=$tail")
        for (i in 0 until size) {
            val r = peekAt(i) ?: continue
            log("[$tag]  [$i] video=${r.videoIndex} chunk=${r.chunkIndex} dur=${"%.3f".format(r.duration)}")
        }
    }
}