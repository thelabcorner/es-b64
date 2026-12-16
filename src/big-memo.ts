// Bounded associative cache. String equality is exact and NUL-safe;
// no sampled hashes or long object property keys in ExtendScript.
export var BIG_MEMO_ENTRIES = 2;
export var BIG_MEMO_MAX_CHARS = 1 << 21;
export interface MemoEntry { src: string; err: boolean; value: any; }
export interface Memo { small: MemoEntry[]; large: MemoEntry[]; }
export function makeMemo(): Memo { return { small: [], large: [] }; }
export function memoClear(m: Memo): void { m.small = []; m.large = []; }
export function memoGet(m: Memo, raw: string, n: number, smallMax: number): MemoEntry | undefined {
  if (n > BIG_MEMO_MAX_CHARS) return undefined;
  var entries = n <= smallMax ? m.small : m.large;
  var i: number;
  for (i = 0; i < entries.length; i++) {
    var e = entries[i];
    if (e.src.length === n && e.src === raw) {
      if (i !== 0) {
        for (; i > 0; i--) entries[i] = entries[i - 1];
        entries[0] = e;
      }
      return e;
    }
  }
  return undefined;
}
export function memoSet(m: Memo, raw: string, n: number, smallMax: number, smallEntries: number, value: any, err: boolean): void {
  if (n > BIG_MEMO_MAX_CHARS) return;
  var entries = n <= smallMax ? m.small : m.large;
  var limit = n <= smallMax ? smallEntries : BIG_MEMO_ENTRIES;
  var i = Math.min(entries.length, limit - 1);
  for (; i > 0; i--) entries[i] = entries[i - 1];
  entries[0] = { src: raw, value: value, err: err };
}
