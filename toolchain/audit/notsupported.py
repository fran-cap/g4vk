#!/usr/bin/env python3
"""NotSupported audit: why does dEQP-VK skip what it skips on g4vk?

Runs a sample of the vk-main mustpass with deqp-vk on g4vk under the no-op
drm-shim and collects the reason text of every NotSupported result.  A case
skips before it renders anything, so the shim gives the reasons the GM45
gives.  Cases known to execute on the hardware (a list of names, e.g. the
non-skip results of a sweep) can be left out, which keeps the run short.

Output directory: reasons.tsv (count, normalised reason, example case),
cases.tsv (case, status, raw reason) and summary.txt.

Runs inside the toolchain container (see docs/release-1.0.md):
  python3 /toolchain/audit/notsupported.py --out /out/app-audit/ns \
      --exclude /out/app-audit/ns/hw-nonskip.txt --every 8
"""
import argparse
import collections
import os
import re
import subprocess
import sys
import threading
import time


def parse_args():
    p = argparse.ArgumentParser()
    p.add_argument("--stage", default="/work/stage")
    p.add_argument("--march", default="core2")
    p.add_argument("--out", required=True)
    p.add_argument("--exclude", help="file of case names to leave out")
    p.add_argument("--every", type=int, default=8, help="sample every Nth case")
    p.add_argument("--only", default="", help="regex over case names")
    p.add_argument("--depth", type=int, default=5,
                   help="also take the first case of every group at this depth")
    p.add_argument("--chunk", type=int, default=4000)
    p.add_argument("--jobs", type=int, default=2)
    p.add_argument("--timeout", type=int, default=60,
                   help="seconds without a finished case before the process is killed")
    p.add_argument("--icd", default="", help="another ICD json (e.g. lavapipe), no shim")
    return p.parse_args()


BEGIN = re.compile(r"^#beginTestCaseResult (\S+)")
RESULT = re.compile(r'<Result StatusCode="([A-Za-z]+)">(.*?)</Result>', re.S)


def parse_qpa(path):
    """-> list of (case, status, text); a started case without a result gets status None."""
    out = []
    if not os.path.exists(path):
        return out
    cur = None
    buf = []
    with open(path, errors="replace") as f:
        for line in f:
            m = BEGIN.match(line)
            if m:
                if cur is not None:
                    out.append((cur, None, ""))
                cur = m.group(1)
                buf = []
                continue
            if cur is None:
                continue
            if "<Result" in line or buf:
                buf.append(line)
                m = RESULT.search("".join(buf))
                if m:
                    out.append((cur, m.group(1), " ".join(m.group(2).split())))
                    cur = None
                    buf = []
    if cur is not None:
        out.append((cur, None, ""))
    return out


class Runner:
    def __init__(self, a, env, deqp_dir):
        self.a = a
        self.env = env
        self.deqp_dir = deqp_dir
        self.lock = threading.Lock()
        self.results = []

    def run_chunk(self, idx, cases):
        work = os.path.join(self.a.out, "work", "c%05d" % idx)
        os.makedirs(work, exist_ok=True)
        todo = list(cases)
        attempt = 0
        done = []
        while todo:
            attempt += 1
            clist = os.path.join(work, "cases-%d.txt" % attempt)
            qpa = os.path.join(work, "log-%d.qpa" % attempt)
            with open(clist, "w") as f:
                f.write("\n".join(todo) + "\n")
            cmd = [os.path.join(self.deqp_dir, "deqp-vk"),
                   "--deqp-caselist-file=" + clist,
                   "--deqp-log-filename=" + qpa,
                   "--deqp-log-images=disable", "--deqp-log-shader-sources=disable",
                   "--deqp-log-flush=enable",
                   "--deqp-surface-type=fbo", "--deqp-surface-width=256",
                   "--deqp-surface-height=256", "--deqp-visibility=hidden"]
            p = subprocess.Popen(cmd, cwd=self.deqp_dir, env=self.env,
                                 stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            last_size = -1
            last_change = time.time()
            while p.poll() is None:
                time.sleep(1)
                try:
                    size = os.path.getsize(qpa)
                except OSError:
                    size = 0
                if size != last_size:
                    last_size = size
                    last_change = time.time()
                elif time.time() - last_change > self.a.timeout:
                    p.kill()
                    p.wait()
                    break
            res = parse_qpa(qpa)
            seen = set()
            for case, status, text in res:
                seen.add(case)
                if status is None:
                    status = "Crash" if p.returncode not in (None, 0, -9) else "Timeout"
                    if p.returncode == -9:
                        status = "Timeout"
                done.append((case, status, text))
            rest = [c for c in todo if c not in seen]
            if len(rest) == len(todo):
                # nothing ran: give up on the first case
                done.append((todo[0], "Crash", "no result"))
                rest = todo[1:]
            todo = rest
            os.remove(qpa) if os.path.exists(qpa) else None
        with self.lock:
            self.results.extend(done)
            n = len(self.results)
        sys.stderr.write("chunk %d done, %d results\n" % (idx, n))


NORMALISE = [
    (re.compile(r"VK_FORMAT_[A-Z0-9_]+"), "VK_FORMAT_*"),
    (re.compile(r"\b0x[0-9a-fA-F]+\b"), "N"),
    (re.compile(r"\b\d+(\.\d+)?\b"), "N"),
    (re.compile(r"at \S+\.(cpp|hpp|inl):N"), ""),
]


def normalise(text):
    for rx, rep in NORMALISE:
        text = rx.sub(rep, text)
    return " ".join(text.split())


def main():
    a = parse_args()
    os.makedirs(a.out, exist_ok=True)
    deqp_dir = "%s/cts-%s" % (a.stage, a.march)
    prefix = "%s/mesa-%s/opt/x200-mesa" % (a.stage, a.march)
    mustpass = os.path.join(deqp_dir, "mustpass", "vk-main.txt.zst")
    names = subprocess.run(["zstd", "-dcq", mustpass], check=True,
                           stdout=subprocess.PIPE).stdout.decode().split()
    exclude = set()
    if a.exclude:
        exclude = set(open(a.exclude).read().split())
    only = re.compile(a.only) if a.only else None
    sample = []
    groups = set()
    n = 0
    for name in names:
        if only and not only.search(name):
            continue
        if name in exclude:
            continue
        n += 1
        g = ".".join(name.split(".")[:a.depth])
        if g not in groups:
            groups.add(g)
            sample.append(name)
        elif n % a.every == 0:
            sample.append(name)
    sys.stderr.write("%d cases in the mustpass, %d excluded, %d sampled\n"
                     % (len(names), len(exclude), len(sample)))

    env = dict(os.environ)
    if a.icd:
        env["VK_DRIVER_FILES"] = env["VK_ICD_FILENAMES"] = a.icd
    else:
        icd = prefix + "/share/vulkan/icd.d/intel_gen4_icd.json"
        env["VK_DRIVER_FILES"] = env["VK_ICD_FILENAMES"] = icd
        env["LD_PRELOAD"] = prefix + "/lib/libintel_noop_drm_shim.so"
        env["INTEL_STUB_GPU_PLATFORM"] = "g4x"
    env["LD_LIBRARY_PATH"] = prefix + "/lib"
    env["MESA_VK_IGNORE_CONFORMANCE_WARNING"] = "1"
    env["MESA_SHADER_CACHE_DISABLE"] = "true"
    env.pop("DISPLAY", None)

    r = Runner(a, env, deqp_dir)
    chunks = [sample[i:i + a.chunk] for i in range(0, len(sample), a.chunk)]
    it = iter(enumerate(chunks))
    itlock = threading.Lock()

    def worker():
        while True:
            with itlock:
                nxt = next(it, None)
            if nxt is None:
                return
            r.run_chunk(*nxt)

    threads = [threading.Thread(target=worker) for _ in range(a.jobs)]
    t0 = time.time()
    for t in threads:
        t.start()
    for t in threads:
        t.join()

    status = collections.Counter()
    reasons = collections.Counter()
    example = {}
    per_group = collections.defaultdict(collections.Counter)
    with open(os.path.join(a.out, "cases.tsv"), "w") as f:
        for case, st, text in sorted(r.results):
            f.write("%s\t%s\t%s\n" % (case, st, text))
            status[st] += 1
            if st == "NotSupported":
                key = normalise(text)
                reasons[key] += 1
                example.setdefault(key, case)
                per_group[key][".".join(case.split(".")[1:3])] += 1
    with open(os.path.join(a.out, "reasons.tsv"), "w") as f:
        for key, cnt in reasons.most_common():
            top = ", ".join("%s %d" % kv for kv in per_group[key].most_common(4))
            f.write("%d\t%s\t%s\t%s\n" % (cnt, key, example[key], top))
    with open(os.path.join(a.out, "summary.txt"), "w") as f:
        f.write("sampled %d of %d (every %d, first of each depth-%d group), %d s\n"
                % (len(sample), len(names), a.every, a.depth, time.time() - t0))
        for st, cnt in status.most_common():
            f.write("%s %d\n" % (st, cnt))
        f.write("distinct reasons %d\n" % len(reasons))
    sys.stdout.write(open(os.path.join(a.out, "summary.txt")).read())


if __name__ == "__main__":
    main()
