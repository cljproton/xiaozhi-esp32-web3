#!/usr/bin/env python3
"""
实时播报有效性与稳定性量化验证工具

用法:
  # 1) 采集 N 秒串口日志
  python3 verify_broadcast.py capture /dev/ttyACM0 600 -o metrics.log

  # 2) 分析日志，输出量化报表
  python3 verify_broadcast.py analyze metrics.log

  # 3) 一键采集+分析
  python3 verify_broadcast.py run /dev/ttyACM0 600

  # 4) 注入测试（无真实新闻时，用 Web API 注入 TTS 请求产生样本）
  python3 verify_broadcast.py inject http://192.168.1.195:8080 123456 6

注：播报吞吐率约 1 条/15s（TTS 合成 + 播放），注入间隔建议 >= 15s，
    否则队列积压触发 TTL 丢弃（这是预期的降级行为，不是 bug）。
"""
import argparse
import re
import sys
import time
from collections import Counter, defaultdict
from dataclasses import dataclass, field
from typing import List, Optional

METRIC_RE = re.compile(r'\[WEB3_METRIC\]\s+(.*)')


@dataclass
class Metrics:
    ingest: List[dict] = field(default_factory=list)   # src, new_count, recv_ms
    enqueue: List[dict] = field(default_factory=list)  # prio, depth, e2e_ms
    dequeue: List[dict] = field(default_factory=list)  # prio, wait_ms
    tts: List[dict] = field(default_factory=list)       # dur_ms, bytes
    play: List[dict] = field(default_factory=list)      # prio, e2e_ms, age_ms
    drops: List[dict] = field(default_factory=list)     # reason, prio
    fetch: List[dict] = field(default_factory=list)     # src, news

    @classmethod
    def parse(cls, lines):
        m = cls()
        kv_re = re.compile(r'(\w+)=([^\s]+)')
        for line in lines:
            hit = METRIC_RE.search(line)
            if not hit:
                continue
            payload = hit.group(1)
            d = dict(kv_re.findall(payload))
            if payload.startswith('ingest'):
                m.ingest.append({k: (int(v) if v.lstrip('-').isdigit() else v) for k, v in d.items()})
            elif payload.startswith('enqueue'):
                m.enqueue.append({k: (int(v) if v.lstrip('-').isdigit() else v) for k, v in d.items()})
            elif payload.startswith('dequeue'):
                m.dequeue.append({k: (int(v) if v.lstrip('-').isdigit() else v) for k, v in d.items()})
            elif payload.startswith('tts'):
                m.tts.append({k: (int(v) if v.lstrip('-').isdigit() else v) for k, v in d.items()})
            elif payload.startswith('play_start'):
                m.play.append({k: (int(v) if v.lstrip('-').isdigit() else v) for k, v in d.items()})
            elif payload.startswith('drop'):
                m.drops.append({k: (int(v) if v.lstrip('-').isdigit() else v) for k, v in d.items()})
            elif payload.startswith('fetch'):
                m.fetch.append({k: (int(v) if v.lstrip('-').isdigit() else v) for k, v in d.items()})
        return m


def percentile(values, p):
    if not values:
        return 0
    s = sorted(values)
    i = int(len(s) * p / 100)
    i = min(i, len(s) - 1)
    return s[i]


def report(m: Metrics):
    print('=' * 60)
    print('实时播报有效性 & 稳定性量化报告')
    print('=' * 60)

    # 有效性
    golden_expected = sum(f.get('news', 0) for f in m.fetch if f.get('src') == 'golden')
    ingested = sum(i.get('new_count', 0) for i in m.ingest)
    plays = len(m.play)
    realtime_plays = sum(1 for p in m.play if p.get('prio') == 1)
    digest_plays = sum(1 for p in m.play if p.get('prio') == 0)

    print('\n【有效性】')
    print(f'  抓取新消息数(ground truth): {golden_expected}')
    print(f'  入库新消息数: {ingested}')
    print(f'  实际播出条数: {plays} (实时 {realtime_plays} / 汇总 {digest_plays})')
    if golden_expected > 0:
        print(f'  播报完整率: {min(100.0, plays * 100.0 / golden_expected):.1f}%')
    else:
        print('  播报完整率: N/A (采样期内无增量新闻，建议先清游标或等待新快讯)')

    e2e = [p['e2e_ms'] for p in m.play if p.get('e2e_ms', -1) > 0]
    age = [p['age_ms'] for p in m.play if p.get('age_ms', -1) >= 0]
    if e2e:
        print(f'  E2E延迟 P50/P95: {percentile(e2e,50)}ms / {percentile(e2e,95)}ms')
    if age:
        print(f'  设备内延迟 P50/P95: {percentile(age,50)}ms / {percentile(age,95)}ms')

    # 优先级正确性
    order = [p.get('prio') for p in m.play]
    inversions = 0
    seen_low = False
    for prio in order:
        if prio == 0:
            seen_low = True
        elif seen_low and prio == 1:
            inversions += 1
    print(f'  优先级逆序次数: {inversions} (实时应在汇总之前)')

    # 稳定性
    print('\n【稳定性】')
    tts_ok = len(m.tts)
    tts_fail = sum(1 for d in m.drops if d.get('reason') == 'tts_fail')
    total_tts = tts_ok + tts_fail
    print(f'  TTS成功/失败: {tts_ok} / {tts_fail}')
    if total_tts:
        print(f'  TTS成功率: {tts_ok * 100.0 / total_tts:.1f}%')

    if m.tts:
        durs = [t.get('dur_ms', 0) for t in m.tts]
        print(f'  TTS耗时 P50/P95: {percentile(durs,50)}ms / {percentile(durs,95)}ms')
        avg = sum(durs) / len(durs)
        print(f'  播报吞吐率: ~{1000.0/avg:.2f} 条/秒 (单条TTS平均 {avg:.0f}ms)')

    waits = [d.get('wait_ms', 0) for d in m.dequeue]
    depths = [e.get('depth', 0) for e in m.enqueue]
    if waits:
        print(f'  队列等待 P50/P95: {percentile(waits,50)}ms / {percentile(waits,95)}ms')
    if depths:
        print(f'  队列深度峰值: {max(depths)}')

    reasons = Counter(d.get('reason', '?') for d in m.drops)
    print(f'  丢弃事件: {dict(reasons)}')
    if plays:
        print(f'  超时丢弃率: {sum(1 for d in m.drops if "expired" in str(d.get("reason")) or d.get("reason")=="ttl") * 100.0 / (plays + len(m.drops)):.1f}%')

    # 验收判定
    print('\n【验收判定】')
    checks = []
    if golden_expected == 0 and ingested == 0 and plays == 0:
        print('  [SKIP] 采样期内无新闻流量，指标无法判定（延长采集时间或触发新快讯）')
    if golden_expected > 0:
        rate = plays * 100.0 / golden_expected
        checks.append(('播报完整率>=95%', rate >= 95))
    if e2e:
        checks.append(('E2E P95<=30s', percentile(e2e,95) <= 30000))
    if total_tts:
        checks.append(('TTS成功率>=80%', tts_ok * 100.0 / total_tts >= 80))
    checks.append(('无优先级逆序', inversions == 0))
    checks.append(('队列峰值<=32', (max(depths) if depths else 0) <= 32))

    for name, ok in checks:
        print(f'  [{"PASS" if ok else "FAIL"}] {name}')
    print('=' * 60)


def capture(port, seconds, out_path):
    import serial
    print(f'采集 {port} 共 {seconds}s -> {out_path}', flush=True)
    ser = serial.Serial(port, 115200, timeout=1)
    ser.reset_input_buffer()
    end = time.time() + seconds
    with open(out_path, 'w', errors='replace') as f:
        while time.time() < end:
            try:
                line = ser.readline().decode('utf-8', 'replace').rstrip()
            except Exception:
                break
            if line:
                f.write(line + '\n')
                if '[WEB3_METRIC]' in line:
                    print(line, flush=True)
    ser.close()
    print(f'采集完成: {out_path}')


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    sub = ap.add_subparsers(dest='cmd', required=True)

    p_cap = sub.add_parser('capture')
    p_cap.add_argument('port')
    p_cap.add_argument('seconds', type=int)
    p_cap.add_argument('-o', '--out', default='metrics.log')

    p_an = sub.add_parser('analyze')
    p_an.add_argument('logfile')

    p_run = sub.add_parser('run')
    p_run.add_argument('port')
    p_run.add_argument('seconds', type=int)
    p_run.add_argument('-o', '--out', default='metrics.log')

    p_inj = sub.add_parser('inject')
    p_inj.add_argument('base_url')
    p_inj.add_argument('pin')
    p_inj.add_argument('count', type=int, default=6)
    p_inj.add_argument('--interval', type=int, default=3, help='注入间隔(秒), 建议>=15')

    args = ap.parse_args()

    if args.cmd == 'capture':
        capture(args.port, args.seconds, args.out)
    elif args.cmd == 'analyze':
        with open(args.logfile, errors='replace') as f:
            m = Metrics.parse(f.readlines())
        report(m)
    elif args.cmd == 'run':
        capture(args.port, args.seconds, args.out)
        with open(args.out, errors='replace') as f:
            m = Metrics.parse(f.readlines())
        report(m)
    elif args.cmd == 'inject':
        import json as _json
        import urllib.request as _url
        import http.cookiejar as _cj
        cj = _cj.CookieJar()
        opener = _url.build_opener(_url.HTTPCookieProcessor(cj))
        def _post(path, data):
            req = _url.Request(args.base_url + path,
                               data=_json.dumps(data).encode(),
                               headers={'Content-Type': 'application/json'},
                               method='POST')
            with opener.open(req, timeout=10) as r:
                return r.read().decode()
        print('login:', _post('/api/login', {'pin': args.pin}), flush=True)
        texts = [
            '测试播报第一条：比特币价格今日上涨百分之二。',
            '测试播报第二条：以太坊网络完成升级。',
            '测试播报第三条：市场成交量创本周新高。',
            '测试播报第四条：主要代币走势平稳。',
            '测试播报第五条：链上活跃地址数量增加。',
            '测试播报第六条：新增两个预置代币。',
            '测试播报第七条：Chainlink 预言机价格更新。',
            '测试播报第八条：钱包余额已同步。',
        ]
        for i in range(args.count):
            t = texts[i % len(texts)]
            print(f'inject {i+1}: {_post("/api/tts_test", {"text": t})}', flush=True)
            time.sleep(args.interval)
        print('injection done', flush=True)


if __name__ == '__main__':
    main()
