import { getBackend } from "../api";
import type { BackendError, SampleDto } from "../api/types";
import { toBackendError } from "../util/errors";
import { appendSamples, newestSeq, SAMPLE_CAP } from "../util/samples";

const PAGE = 1000;
const MIN_FETCH_GAP_MS = 300;

/**
 * Sample buffer of one node: loads the existing samples in pages, then fetches increments when the
 * node reports a higher sampleCount (at most a few times per second). Capped at SAMPLE_CAP.
 */
export class SampleFeed {
  /** Oldest first. Mutated in place; read `version` to react to changes. */
  samples: SampleDto[] = [];
  version = $state(0);
  loading = $state(true);
  /** The last fetch failed; cleared by the next successful fetch. */
  error = $state.raw<BackendError | null>(null);
  /** Rows dropped at the front because of the cap, summed over the lifetime of the feed. */
  droppedTotal = 0;

  private fetching = false;
  private again = false;
  private disposed = false;
  private lastFetch = Number.NEGATIVE_INFINITY;
  private timer: ReturnType<typeof setTimeout> | null = null;

  constructor(
    private readonly twinId: string,
    private readonly path: string,
  ) {
    void this.run();
  }

  /** Call when the node reports its sampleCount. */
  notify(sampleCount: number): void {
    if (this.disposed) return;
    if (sampleCount <= newestSeq(this.samples)) return;
    this.schedule();
  }

  /** Tries again after an error. */
  retry(): void {
    if (this.disposed || this.fetching) return;
    this.error = null;
    this.loading = this.samples.length === 0;
    void this.run();
  }

  dispose(): void {
    this.disposed = true;
    if (this.timer !== null) clearTimeout(this.timer);
    this.timer = null;
  }

  private schedule(): void {
    if (this.disposed || this.timer !== null) return;
    if (this.fetching) {
      this.again = true;
      return;
    }
    const wait = Math.max(0, this.lastFetch + MIN_FETCH_GAP_MS - performance.now());
    this.timer = setTimeout(() => {
      this.timer = null;
      void this.run();
    }, wait);
  }

  private async run(): Promise<void> {
    if (this.fetching || this.disposed) return;
    this.fetching = true;
    try {
      const backend = getBackend();
      for (;;) {
        const after = newestSeq(this.samples);
        const page = await backend.getSamples(this.twinId, this.path, after, PAGE);
        if (this.disposed) return;
        if (page.samples.length > 0) {
          const { dropped } = appendSamples(this.samples, page.samples, SAMPLE_CAP);
          this.droppedTotal += dropped;
          this.version++;
        }
        this.error = null;
        const newest = newestSeq(this.samples);
        if (page.samples.length < PAGE || newest >= page.newestSeq) break;
      }
    } catch (e) {
      if (!this.disposed) this.error = toBackendError(e);
    } finally {
      this.fetching = false;
      this.loading = false;
      this.lastFetch = performance.now();
      if (this.again && !this.disposed) {
        this.again = false;
        this.schedule();
      }
    }
  }
}
