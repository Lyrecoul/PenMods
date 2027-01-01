'use strict';

// MathJax 转换线程池。
// 每个 worker 线程持有自己的一份 MathJax（独立 V8 isolate 与堆），一次只接一个转换请求；
// 主线程只负责缓存、参数校验与 resvg 光栅化，不再被同步的 MathJax 转换阻塞。
// 这样多条公式请求能真正分到不同核心上并行，而不是在单线程事件循环里排队。
//
// 失败处理：
//   - 转换本身抛错（LaTeX 语法错误等）：原样带回错误（texError=true），由调用方按原来的 500 返回；
//   - worker 崩溃 / 超时 / 启动失败：拒绝当前任务并重建 worker，调用方回退到进程内渲染；
//   - 连续启动失败达到上限后整个池判为不可用（blocked），后续请求直接走进程内渲染。
const { Worker } = require('worker_threads');

const MAX_START_FAILURES = 3;
const RESPAWN_DELAY_MS = 500;
// 单条公式最长转换时间。长公式换行会多次转换（最多几十次），留足余量；真正卡死就终止重建。
const JOB_TIMEOUT_MS = 8000;
// 兜住异常膨胀的公式：超过上限 V8 让该 worker 报错退出，池重建它，主进程不受影响。
// 实测（worker 连续处理 4 批 12 条公式）默认堆上限下进程 RSS 会涨约 14MB/worker；限到 48+8MB
// 后只涨约 6MB/worker，且长公式压测（6 行加法链、长中文硬切）无 OOM/错误。设备内存只有 460MB。
const WORKER_HEAP_MB = { maxOldGenerationSizeMb: 48, maxYoungGenerationSizeMb: 8 };

class TexPool {
    constructor(options) {
        const opts = options || {};
        this.size = Math.max(1, opts.size || 1);
        this.workerScript = opts.workerScript;
        this.workerData = opts.workerData || {};
        this.timeoutMs = opts.timeoutMs || JOB_TIMEOUT_MS;
        this.log = opts.log || (() => { });
        this.slots = [];
        this.queue = [];
        this.nextJobId = 1;
        this.closed = false;
        this.blocked = false;
        this.startFailures = 0;
        this.respawnTimer = null;
    }

    start() {
        for (let i = 0; i < this.size; i++) this._spawn();
    }

    unavailable() {
        return this.closed || this.blocked;
    }

    readyCount() {
        let n = 0;
        for (const slot of this.slots) {
            if (slot.ready && !slot.dead) n++;
        }
        return n;
    }

    _spawn() {
        if (this.closed || this.blocked) return;
        let worker;
        try {
            worker = new Worker(this.workerScript, {
                workerData: this.workerData,
                resourceLimits: WORKER_HEAP_MB
            });
        } catch (err) {
            this._onSpawnError(err);
            return;
        }
        const slot = { worker: worker, ready: false, dead: false, job: null };
        this.slots.push(slot);
        worker.on('message', (msg) => this._onMessage(slot, msg));
        worker.on('error', (err) => this._retire(slot, err, !slot.ready));
        worker.on('exit', (code) => {
            this._retire(slot, new Error(`MathJax worker 退出（code=${code}）`), !slot.ready);
        });
    }

    _onSpawnError(err) {
        this.startFailures++;
        this.log(`MathJax worker 启动异常：${err && err.message}`);
        if (this.startFailures >= MAX_START_FAILURES) {
            this._block(err || new Error('MathJax worker 无法启动'));
            return;
        }
        this._scheduleRespawn();
    }

    _scheduleRespawn() {
        if (this.closed || this.blocked || this.respawnTimer) return;
        this.respawnTimer = setTimeout(() => {
            this.respawnTimer = null;
            if (this.closed || this.blocked) return;
            for (let i = this.slots.length; i < this.size; i++) this._spawn();
            this._dispatch();
        }, RESPAWN_DELAY_MS);
        if (typeof this.respawnTimer.unref === 'function') this.respawnTimer.unref();
    }

    _retire(slot, err, countAsStartFailure) {
        if (slot.dead) return;
        slot.dead = true;
        const idx = this.slots.indexOf(slot);
        if (idx >= 0) this.slots.splice(idx, 1);
        if (slot.job) {
            const job = slot.job;
            slot.job = null;
            if (job.timer) clearTimeout(job.timer);
            job.reject(err);
        }
        try { slot.worker.removeAllListeners(); } catch (cleanupErr) { /* 已断开 */ }
        try {
            const stopped = slot.worker.terminate();
            if (stopped && typeof stopped.catch === 'function') stopped.catch(() => { });
        } catch (cleanupErr) { /* 已退出 */ }

        if (this.closed) return;
        if (countAsStartFailure) {
            this.startFailures++;
            this.log(`MathJax worker 启动失败：${err.message}`);
            if (this.startFailures >= MAX_START_FAILURES) {
                this._block(err);
                return;
            }
        } else if (!this.blocked) {
            this.log(`MathJax worker 意外退出，将重建：${err.message}`);
        }
        this._scheduleRespawn();
    }

    _block(err) {
        if (this.blocked) return;
        this.blocked = true;
        this.log(`MathJax worker 池不可用，后续回退到进程内渲染：${err.message}`);
        if (this.respawnTimer) {
            clearTimeout(this.respawnTimer);
            this.respawnTimer = null;
        }
        const slots = this.slots.splice(0);
        for (const slot of slots) {
            slot.dead = true;
            if (slot.job) {
                const job = slot.job;
                slot.job = null;
                if (job.timer) clearTimeout(job.timer);
                job.reject(err);
            }
            try { slot.worker.removeAllListeners(); } catch (cleanupErr) { /* 已断开 */ }
            try {
                const stopped = slot.worker.terminate();
                if (stopped && typeof stopped.catch === 'function') stopped.catch(() => { });
            } catch (cleanupErr) { /* 已退出 */ }
        }
        for (const job of this.queue.splice(0)) job.reject(err);
    }

    _onTimeout(slot) {
        const job = slot.job;
        if (!job) return;
        slot.job = null;
        job.timer = null;
        const err = new Error(`MathJax 转换超时（${this.timeoutMs}ms）`);
        this.log(err.message);
        job.reject(err);
        this._retire(slot, err, false);
    }

    _onMessage(slot, msg) {
        if (slot.dead || !msg || typeof msg !== 'object') return;
        if (msg.type === 'ready') {
            slot.ready = true;
            this.startFailures = 0;
            this._dispatch();
            return;
        }
        const job = slot.job;
        if (!job || msg.id !== job.id) return;
        slot.job = null;
        if (job.timer) {
            clearTimeout(job.timer);
            job.timer = null;
        }
        if (msg.type === 'result') {
            job.resolve(msg.wrapped);
        } else if (msg.type === 'error') {
            const err = new Error(msg.message || 'MathJax 转换失败');
            err.texError = true;
            job.reject(err);
        } else {
            job.reject(new Error('MathJax worker 返回了未知消息'));
        }
        this._dispatch();
    }

    _dispatch() {
        if (this.closed || this.blocked) return;
        for (const slot of this.slots) {
            if (this.queue.length === 0) break;
            if (!slot.ready || slot.job || slot.dead) continue;
            const job = this.queue.shift();
            slot.job = job;
            job.timer = setTimeout(() => this._onTimeout(slot), this.timeoutMs);
            try {
                slot.worker.postMessage({ id: job.id, request: job.request });
            } catch (err) {
                slot.job = null;
                if (job.timer) clearTimeout(job.timer);
                job.timer = null;
                job.reject(err);
                this._retire(slot, err, false);
                continue;
            }
        }
    }

    render(request) {
        return new Promise((resolve, reject) => {
            if (this.closed || this.blocked) {
                const err = new Error('MathJax worker 池不可用');
                err.poolUnavailable = true;
                reject(err);
                return;
            }
            if (this.queue.length >= 64) {
                const err = new Error('MathJax worker 队列已满');
                reject(err);
                return;
            }
            const job = {
                id: this.nextJobId++,
                request: request,
                resolve: resolve,
                reject: reject,
                timer: null
            };
            this.queue.push(job);
            this._dispatch();
        });
    }

    close() {
        if (this.closed) return;
        this.closed = true;
        if (this.respawnTimer) {
            clearTimeout(this.respawnTimer);
            this.respawnTimer = null;
        }
        const err = new Error('服务正在关闭');
        for (const job of this.queue.splice(0)) job.reject(err);
        for (const slot of this.slots.splice(0)) {
            slot.dead = true;
            if (slot.job) {
                const job = slot.job;
                slot.job = null;
                if (job.timer) clearTimeout(job.timer);
                job.reject(err);
            }
            try { slot.worker.removeAllListeners(); } catch (cleanupErr) { /* 已断开 */ }
            try {
                const stopped = slot.worker.terminate();
                if (stopped && typeof stopped.catch === 'function') stopped.catch(() => { });
            } catch (cleanupErr) { /* 已退出 */ }
        }
    }
}

module.exports = { TexPool };
