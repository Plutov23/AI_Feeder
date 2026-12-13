const WEIGHT_PROPERTY = 'aif_weight'
const WEIGHT_MAX_AGE_MS = 15000
const FEEDER_PROPERTIES = Object.freeze({
  weight: WEIGHT_PROPERTY,
  count: 'aif_count',
  presenceSeconds: 'aif_ir_seconds',
  presenceEvent: 'aif_ir_event',
  time: 'aif_time',
  timer: 'aif_timer',
  feed: 'aif_feed',
  result: 'aif_result',
  aiInput: 'aif_ai_input'
})

function readDailyAnalysis(value) {
  if (typeof value !== 'string') return null
  const match = /^(ai-[a-z0-9-]+)\|(\d{4}-\d{2}-\d{2})\|(running|ok|error)\|([\s\S]*)$/.exec(value)
  return match ? { id: match[1], date: match[2], state: match[3], text: match[4] } : null
}

function formatCareAdvice(value) {
  if (typeof value !== 'string' || !value.trim()) return null
  const lines = value.trim().split(/\r?\n/)
  const meal = /^@meal:(-1\.0|\d+\.\d),(-1\.0|\d+\.\d),(-|\d{2}:\d{2}),(-|\d{2}:\d{2}),(-1|\d+),(-1|\d+),(-1|\d+)$/.exec(lines[0])
  if (meal) {
    const [, first, current, from, to, visits, dwell, yesterday] = meal
    lines.shift()
    const sentences = []
    if (Number(first) >= 0 && Number(current) >= 0 && from !== '-' && to !== '-') {
      const delta = Number((Number(current) - Number(first)).toFixed(1))
      const change = delta < 0 ? `净少了 ${-delta} 克`
        : (delta > 0 ? `净多了 ${delta} 克` : '没有净变化')
      sentences.push(`今天 ${from} 到 ${to}，测到的粮食重量${change}。`)
    } else if (Number(current) >= 0) {
      sentences.push(`现在称到 ${Number(current)} 克，今天的重量记录还不足以比较变化。`)
    } else {
      sentences.push('暂未获取余粮读数，今天的粮重变化暂时未知。')
    }
    if (Number(visits) >= 0) {
      sentences.push(Number(visits) === 0 ? '今天暂未记录到有效靠近食盆。'
        : `今天记录到宠物靠近食盆 ${visits} 次。`)
    } else {
      sentences.push('今天暂未获取靠近食盆的次数。')
    }
    const duration = seconds => {
      const minutes = Math.floor(seconds / 60)
      const rest = seconds % 60
      return minutes ? `${minutes} 分钟${rest ? ` ${rest} 秒` : ''}` : `${rest} 秒`
    }
    if (Number(dwell) >= 0) {
      const change = Number(yesterday) < 0 ? null : Number(dwell) - Number(yesterday)
      if (Number(dwell) > 0) sentences.push(`已结束的停留累计约 ${duration(Number(dwell))}。`)
      else if (Number(visits) > 0) sentences.push('停留时长要等离开食盆后才计入。')
      if (change) sentences.push(`比昨天同一时段${change > 0 ? '长' : '短'}约 ${duration(Math.abs(change))}。`)
      else if (change === null) sentences.push('暂没有昨天同一时段的停留记录可以比较。')
    } else {
      sentences.push('停留时长暂未获取。')
    }
    return { summary: sentences.join(''), text: lines.join('\n').trim() }
  }
  const snapshot = /^@facts:(\d+),(\d+),(\d+),(\d+),(-1|\d+),(-1\.0|\d+\.\d),(-|\d{2}:\d{2}),([01]),([01])$/.exec(lines[0])
  const facts = []
  if (snapshot) {
    lines.shift()
    const [, manualOk, manualFail, timerOk, timerFail, ir, weight, lastTime, timer, ok] = snapshot
    facts.push(
      { label: '手动出粮', value: `完成 ${manualOk} · 失败 ${manualFail}` },
      { label: '定时出粮', value: `完成 ${timerOk} · 失败 ${timerFail}` },
      { label: '有效遮挡', value: Number(ir) < 0 ? '暂无读数' : ir + ' 次' },
      { label: 'HX711 实测余粮', value: Number(weight) < 0 ? '暂未获取' : Number(weight) + ' g' }
    )
    if (lastTime !== '-') {
      facts.push({
        label: '最近出粮',
        value: `${lastTime} · ${timer === '1' ? '定时' : '手动'}${ok === '1' ? '完成' : '失败'}`
      })
    }
  }
  const advice = lines.find(line => /^照护建议[：:]/.test(line.trim()))
  const reason = lines.find(line => /^(为什么|今日观察)[：:]/.test(line.trim()))
  if (snapshot && advice && reason) {
    return { advice: advice.trim().replace(/^照护建议[：:]\s*/, ''),
      reason: reason.trim().replace(/^(为什么|今日观察)[：:]\s*/, ''), facts }
  }
  return { text: lines.join('\n'), facts }
}

function readNumber(value) {
  if (typeof value !== 'number' &&
      (typeof value !== 'string' || value.trim() === '')) return null
  const number = Number(value)
  return Number.isFinite(number) && number >= 0 ? number : null
}

function readTimedNumber(property, start, end) {
  const time = reportTimestamp(property?.time)
  const value = readNumber(property?.value)
  return time !== null && time >= start && time <= end && value !== null
    ? { time, value } : null
}

function reportTimestamp(value) {
  if (typeof value !== 'number' && typeof value !== 'string') return null
  const timestamp = /^\d+$/.test(String(value)) ? Number(value) : Date.parse(value)
  return Number.isFinite(timestamp) && timestamp > 0 &&
    Number.isFinite(new Date(timestamp).getTime()) ? timestamp : null
}

function isRecentWeightSample(property, now = Date.now()) {
  const timestamp = reportTimestamp(property?.time)
  return timestamp !== null && timestamp <= now && now - timestamp <= WEIGHT_MAX_AGE_MS
}

function readRecentWeightGrams(property, now = Date.now()) {
  return isRecentWeightSample(property, now) ? readNumber(property.value) : null
}

function readTimer(value) {
  if (value === true || value === 1 || value === '1' || value === 'true') {
    return true
  }
  if (value === false || value === 0 || value === '0' || value === 'false') {
    return false
  }
  return null
}

function readResult(value) {
  if (value == null || (typeof value === 'string' && value.trim() === '')) {
    return { label: '暂无回执', receipt: null }
  }
  if (typeof value !== 'string' || value.length > 128) {
    return { label: '回执格式异常', receipt: null }
  }
  try {
    const result = JSON.parse(value)
    if (result && typeof result.id === 'string' && result.id &&
        typeof result.ok === 'boolean') {
      const label = result.ok ? (result.mode === 'log' ? '设备已记录指令' : '动作已完成') : '动作失败'
      return { label, receipt: result }
    }
  } catch {
    return { label: '回执格式异常', receipt: null }
  }
  return { label: '回执格式异常', receipt: null }
}

function readFeederProperties(properties) {
  const values = Object.create(null)
  for (const item of properties) {
    if (item && typeof item.identifier === 'string') {
      values[item.identifier] = item
    }
  }

  const weight = readNumber(values[FEEDER_PROPERTIES.weight]?.value)
  const count = readNumber(values[FEEDER_PROPERTIES.count]?.value)
  const time = values[FEEDER_PROPERTIES.time]?.value
  const timer = readTimer(values[FEEDER_PROPERTIES.timer]?.value)
  const result = readResult(values[FEEDER_PROPERTIES.result]?.value)
  return {
    weight: weight === null ? '—' : weight.toFixed(1).replace(/\.0$/, ''),
    hasWeight: weight !== null,
    count: Number.isInteger(count) ? String(count) : '—',
    hasCount: Number.isInteger(count),
    time: typeof time === 'string' && /^(?:[01]\d|2[0-3]):[0-5]\d$/.test(time)
      ? time
      : '—',
    timerEnabled: timer,
    timer: timer === null ? '等待上报' : (timer ? '已开启' : '已关闭'),
    hasScheduleProperties: !!(values[FEEDER_PROPERTIES.time] && values[FEEDER_PROPERTIES.timer]),
    hasFeedProperties: !!(values[FEEDER_PROPERTIES.feed] && values[FEEDER_PROPERTIES.result]),
    result: result.label,
    feedReceipt: result.receipt,
    resultAt: result.receipt ? reportTimestamp(values[FEEDER_PROPERTIES.result]?.time) : null
  }
}

function readFeedHistory(items, start, end) {
  const records = []
  for (const item of items) {
    const { receipt } = readResult(item?.value)
    const scheduled = receipt?.source === 'timer'
    const time = reportTimestamp(scheduled ? receipt.at : item?.time)
    if (time === null || time < start || time > end || receipt?.mode !== 'servo') continue
    records.push({
      id: receipt.id,
      time,
      scheduled,
      ok: receipt.ok,
      source: scheduled ? '定时出粮' : '手动出粮',
      result: receipt.ok ? '动作已完成' : '动作失败'
    })
  }
  const seen = new Set()
  return records.sort((a, b) => a.time - b.time).filter(item => {
    if (seen.has(item.id)) return false
    seen.add(item.id)
    return true
  }).reverse()
}

function readPresenceHistory(items, start, end) {
  const visits = new Map()
  for (const item of items) {
    let visit
    try {
      if (typeof item?.value !== 'string' || item.value.length > 128) continue
      visit = JSON.parse(item.value)
    } catch {
      continue
    }
    const time = reportTimestamp(visit?.at)
    if (time === null || time < start || time > end ||
        typeof visit.id !== 'string' || !/^ir-[0-9a-f]{8}$/.test(visit.id) ||
        !Number.isInteger(visit.ms) || visit.ms < 2000 || visits.has(visit.id)) continue
    const duration = Math.round(visit.ms / 1000)
    const minutes = Math.floor(duration / 60)
    const seconds = duration % 60
    visits.set(visit.id, {
      id: visit.id,
      endedAt: time,
      duration: minutes ? `${minutes} 分 ${seconds} 秒` : `${seconds} 秒`
    })
  }
  return [...visits.values()].sort((a, b) => b.endedAt - a.endedAt)
}

function summarizeFeedHistory(records) {
  const manual = { completed: 0, failed: 0 }
  const scheduled = { completed: 0, failed: 0 }
  for (const record of records) {
    const totals = record.scheduled ? scheduled : manual
    totals[record.ok ? 'completed' : 'failed']++
  }
  return { manual, scheduled, latest: records[0] || null }
}

function summarizeWeightHistory(items, start, end) {
  const slots = Array(7).fill(null)
  for (const item of items) {
    const time = reportTimestamp(item?.time)
    const weight = readNumber(item?.value)
    if (time === null || time < start || time > end || weight === null) continue
    const index = Math.min(slots.length - 1,
      Math.floor((time - start) / (end - start) * slots.length))
    if (!slots[index] || time > slots[index].time) slots[index] = { time, weight }
  }

  const samples = slots.filter(Boolean)
  if (samples.length < 2) return { bars: [], delta: '', error: false }
  const last = samples[samples.length - 1]
  const maximum = Math.max(...samples.map(sample => sample.weight))
  const delta = Number((last.weight - samples[0].weight).toFixed(1))
  return {
    bars: slots.map((sample, index) => ({
      index,
      height: sample ? Math.max(2, Math.round(maximum ? sample.weight / maximum * 39 : 0)) : 0,
      latest: sample === last
    })),
    delta: (delta < 0 ? '−' : delta > 0 ? '+' : '') + Math.abs(delta) + ' g',
    error: false
  }
}

function legacyAnalysisMetrics(observation) {
  const weight = observation.match(/余粮(?:从|由)\s*(\d+(?:\.\d+)?)\s*g\s*(?:升|降|变|增|减)*至\s*(\d+(?:\.\d+)?)\s*g/i)
  const visits = observation.match(/(?:事件|到访)(?:次数)?(?:从|由)\s*(\d+)\s*次\s*(?:升|降|变|增|减)*至\s*(\d+)\s*次/)
  if (!weight || !visits) return null

  const time = observation.match(/最近[^。；\n]*?(\d{1,2}-\d{1,2})\s+(\d{1,2}:\d{2})/)
  const trend = (previous, current) => {
    const change = Number(current) - Number(previous)
    return change === 0 ? '持平' : (change > 0 ? '增加' : '减少')
  }

  return {
    conclusion: `剩粮${trend(weight[1], weight[2])}，靠近食盆的次数${trend(visits[1], visits[2])}`,
    facts: [
      { label: '余粮', value: `${weight[1]}→${weight[2]} g` },
      { label: '靠近食盆', value: `${visits[1]}→${visits[2]} 次` },
      ...(time ? [{ label: '最近靠近', value: `${time[1]} ${time[2]}` }] : [])
    ]
  }
}

function formatFeederAnalysis(reply) {
  const sections = Object.create(null)
  for (const line of reply.split(/\r?\n/)) {
    const match = line.trim().match(/^(结论|数据|先做|观察|核实|就医)\s*[:：]\s*(.+)$/)
    if (match) sections[match[1]] = match[2].trim()
  }

  if (sections.结论 && sections.先做 && sections.就医) {
    const facts = (sections.数据 || '').split(/[；;]/).flatMap(item => {
      const match = item.trim().match(/^(余粮|到访|最近(?:到访)?)\s*[:：]?\s*(\S.*)$/)
      if (!match) return []
      const label = match[1] === '余粮' ? '余粮' : (match[1] === '到访' ? '靠近食盆' : '最近靠近')
      return [{ label, value: match[2].trim() }]
    })
    return { conclusion: sections.结论, facts, action: sections.先做, care: sections.就医, details: '' }
  }

  if (sections.观察 && sections.核实 && sections.就医) {
    const metrics = legacyAnalysisMetrics(sections.观察)
    const action = metrics && /(?:核实|核对|确认)实际进食/.test(sections.核实)
      ? '先确认宠物今天实际吃了多少。'
      : sections.核实.split(/[；。]/)[0]
    const care = sections.就医.replace(/[；。](?:不能|不可|无法)(?:凭|仅凭)传感器[^。]*。?$/, '')
    return {
      conclusion: metrics?.conclusion || '查看本次观察',
      facts: metrics?.facts || [],
      observation: metrics ? '' : sections.观察,
      action,
      care,
      details: reply
    }
  }

  return null
}

module.exports = {
  FEEDER_PROPERTIES, WEIGHT_PROPERTY, readFeederProperties, readFeedHistory, reportTimestamp, readDailyAnalysis,
  summarizeFeedHistory, summarizeWeightHistory, formatFeederAnalysis, readRecentWeightGrams, formatCareAdvice,
  readTimedNumber, readPresenceHistory
}
