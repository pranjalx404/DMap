/**
 * DMap v1 — Multi-Country Spatial SEIRD & Rule-Based Lookup Client
 * File: index.js
 */

(function () {
  'use strict';

  const BASE_URL = (window.location.origin && window.location.origin.startsWith('http'))
    ? window.location.origin
    : 'http://localhost:8080';

  const $ = id => document.getElementById(id);

  // State
  let presets = { diseases: [], countries: [] };
  let worldMap = null;
  let simResult = null;
  let focusedCountryId = null; // null = Global Aggregate (or single-mode country)
  let scrubDay = 180;
  let maxDays = 180;
  let isLog = false;
  let isPlaying = false;
  let animTimer = null;
  let debounceTimer = null;
  let mapPathElements = new Map(); // iso_n3 -> SVGPathElement

  const el = {
    status: $('engineStatus'),
    disease: $('diseasePreset'),
    pathogen: $('inputPathogen'),
    tx: $('inputTransmission'),
    r0: $('inputR0'), valR0: $('valR0'),
    inc: $('inputIncubation'), valInc: $('valIncubation'),
    inf: $('inputInfectious'), valInf: $('valInfectious'),
    cfr: $('inputCfr'), valCfr: $('valCfr'),
    severe: $('inputSevere'), valSevere: $('valSevere'),
    asymp: $('inputAsymp'), valAsymp: $('valAsymp'),
    res: $('inputResistance'), valRes: $('valResistance'),

    country: $('countryPreset'),
    multiCountry: $('toggleMultiCountry'),
    overrideToggle: $('toggleOverride'),
    conditionBox: $('countryConditionControls'),
    sanitation: $('inputSanitation'), valSanitation: $('valSanitation'),
    crowding: $('inputCrowding'), valCrowding: $('valCrowding'),
    contact: $('inputContact'), valContact: $('valContact'),
    beds: $('inputBeds'), valBeds: $('valBeds'),
    healthcare: $('inputHealthcare'), valHealthcare: $('valHealthcare'),
    climate: $('inputClimate'),
    travel: $('inputTravel'), valTravel: $('valTravel'),
    pop: $('inputPopulation'),
    medianAge: $('inputMedianAge'),

    vaccine: $('inputVaccine'), valVaccine: $('valVaccine'),
    npi: $('inputNpi'), valNpi: $('valNpi'),
    border: $('inputBorder'), valBorder: $('valBorder'),
    days: $('inputDays'),
    initial: $('inputInitial'),
    btnRun: $('btnRun'),

    statPeak: $('statPeak'), statPeakDay: $('statPeakDay'),
    statDeaths: $('statDeaths'), statCfr: $('statCfr'),
    statAttack: $('statAttack'), statTotalCases: $('statTotalCases'),
    statCountries: $('statCountries'), statSpreadRisk: $('statSpreadRisk'),
    statCure: $('statCure'), statOverloadDays: $('statOverloadDays'),

    scrubber: $('scrubber'),
    scrubLabel: $('scrubLabel'),
    btnPlay: $('btnPlay'),
    playSpeed: $('playSpeed'),

    mapSvg: $('worldMapSvg'),
    mapCountries: $('mapCountriesLayer'),
    mapArcs: $('mapArcsLayer'),
    mapMarkers: $('mapMarkersLayer'),
    mapTooltip: $('mapTooltip'),
    mapMetric: $('mapMetric'),
    mapDayStatus: $('mapDayStatus'),
    mapLegendMax: $('mapLegendMax'),
    btnResetMap: $('btnResetMap'),

    chartFocusTitle: $('chartFocusTitle'),
    btnClearFocus: $('btnClearFocus'),
    btnScale: $('btnScale'),
    canvas: $('chartCanvas'),
    tooltip: $('tooltip'),

    anaOverallName: $('anaOverallName'), anaOverallPct: $('anaOverallPct'),
    anaSpreadName: $('anaSpreadName'), anaSpreadSub: $('anaSpreadSub'),
    anaKillName: $('anaKillName'), anaKillSub: $('anaKillSub'),
    anaStealthName: $('anaStealthName'), anaStealthSub: $('anaStealthSub'),
    cureSummaryText: $('cureSummaryText'),
    interventionsList: $('interventionsList'),
    compareTableBody: $('compareTableBody'),
    countriesTableBody: $('countriesTableBody'),
    countryModifierBanner: $('countryModifierBanner'),

    lookupSearch: $('lookupSearch'),
    lookupPathogen: $('lookupPathogen'),
    lookupTx: $('lookupTx'),
    lookupCardsGrid: $('lookupCardsGrid')
  };

  function escapeHtml(str) {
    return String(str ?? '').replace(/[&<>"']/g, ch => ({
      '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;'
    }[ch]));
  }

  function formatNum(n) { return Number(n || 0).toLocaleString(); }
  function formatCompact(n) {
    if (n >= 1e9) return (n / 1e9).toFixed(1) + 'B';
    if (n >= 1e6) return (n / 1e6).toFixed(1) + 'M';
    if (n >= 1e3) return (n / 1e3).toFixed(0) + 'k';
    return Math.round(n);
  }

  function projectLatLon(lat, lon) {
    const W = 1000, H = 480, LAT_MAX = 84, LAT_MIN = -58;
    const clampedLat = Math.max(LAT_MIN, Math.min(LAT_MAX, lat));
    return [
      ((lon + 180) / 360) * W,
      ((LAT_MAX - clampedLat) / (LAT_MAX - LAT_MIN)) * H
    ];
  }

  // Load presets & offline world map geometry
  async function init() {
    try {
      const [presetsRes, mapRes] = await Promise.all([
        fetch(`${BASE_URL}/api/presets`),
        fetch(`${BASE_URL}/world_map.json`)
      ]);
      if (!presetsRes.ok) throw new Error('Presets fetch failed');
      presets = await presetsRes.json();
      if (mapRes.ok) {
        worldMap = await mapRes.json();
      }
      populateSelects();
      buildWorldMapSvg();
      renderLookupLibrary();
      applyDiseasePreset('covid19_wild', false);
      applyCountryPreset('usa', false);
      await simulate();
    } catch (err) {
      el.status.className = 'status-badge offline';
      el.status.textContent = '● C++ Engine Offline (Run seir_engine.exe)';
    }
  }

  function populateSelects() {
    el.disease.innerHTML = presets.diseases.map(d =>
      `<option value="${escapeHtml(d.id)}">${escapeHtml(d.name)}</option>`
    ).join('');

    el.country.innerHTML = presets.countries.map(c =>
      `<option value="${escapeHtml(c.id)}">${escapeHtml(c.name)} (${escapeHtml(c.region)})</option>`
    ).join('');
  }

  function applyDiseasePreset(id, runSim = true) {
    const d = presets.diseases.find(x => x.id === id);
    if (!d) return;
    el.disease.value = d.id;
    el.pathogen.value = d.pathogen_type;
    el.tx.value = d.transmission_mode;
    el.r0.value = d.r0; el.valR0.textContent = d.r0;
    el.inc.value = d.incubation_days; el.valInc.textContent = d.incubation_days;
    el.inf.value = d.infectious_days; el.valInf.textContent = d.infectious_days;
    el.cfr.value = d.base_cfr_pct; el.valCfr.textContent = d.base_cfr_pct + '%';
    el.severe.value = d.severe_rate_pct; el.valSevere.textContent = d.severe_rate_pct + '%';
    el.asymp.value = d.asymptomatic_pct; el.valAsymp.textContent = d.asymptomatic_pct + '%';
    el.res.value = d.drug_resistance_pct; el.valRes.textContent = d.drug_resistance_pct + '%';
    if (runSim) scheduleSimulate();
  }

  function applyCountryPreset(id, runSim = true) {
    const c = presets.countries.find(x => x.id === id);
    if (!c) return;
    el.country.value = c.id;
    el.sanitation.value = c.sanitation_pct; el.valSanitation.textContent = c.sanitation_pct + '%';
    el.crowding.value = c.housing_crowding; el.valCrowding.textContent = c.housing_crowding;
    el.contact.value = c.contact_factor; el.valContact.textContent = c.contact_factor;
    el.beds.value = c.beds_per_1000; el.valBeds.textContent = c.beds_per_1000;
    el.healthcare.value = c.healthcare_index; el.valHealthcare.textContent = c.healthcare_index;
    el.climate.value = c.climate;
    el.travel.value = c.travel_connectivity; el.valTravel.textContent = c.travel_connectivity;
    el.pop.value = c.population;
    el.medianAge.value = c.median_age;

    if (c.id === 'custom') {
      el.overrideToggle.checked = true;
      el.conditionBox.classList.remove('locked');
    }
    if (runSim) scheduleSimulate();
  }

  function scheduleSimulate() {
    clearTimeout(debounceTimer);
    debounceTimer = setTimeout(simulate, 80);
  }

  function buildPayload() {
    maxDays = parseInt(el.days.value, 10) || 180;
    return {
      origin_country_id: el.country.value || 'usa',
      multi_country: el.multiCountry.checked,
      override_country_conditions: el.overrideToggle.checked || el.country.value === 'custom',
      population: parseFloat(el.pop.value) || 335000000,
      initial_infected: parseFloat(el.initial.value) || 100,
      pathogen_type: el.pathogen.value,
      transmission_mode: el.tx.value,
      r0: parseFloat(el.r0.value) || 2.8,
      incubation_days: parseFloat(el.inc.value) || 5.2,
      infectious_days: parseFloat(el.inf.value) || 7.0,
      base_cfr_pct: parseFloat(el.cfr.value) || 0,
      severe_rate_pct: parseFloat(el.severe.value) || 10,
      asymptomatic_pct: parseFloat(el.asymp.value) || 0,
      drug_resistance_pct: parseFloat(el.res.value) || 0,
      beds_per_1000: parseFloat(el.beds.value) || 2.8,
      healthcare_index: parseFloat(el.healthcare.value) || 75,
      sanitation_pct: parseFloat(el.sanitation.value) || 85,
      housing_crowding: parseFloat(el.crowding.value) || 1.0,
      contact_factor: parseFloat(el.contact.value) || 1.0,
      travel_connectivity: parseFloat(el.travel.value) || 0.75,
      median_age: parseFloat(el.medianAge.value) || 35,
      climate: el.climate.value,
      vaccine_coverage_pct: parseFloat(el.vaccine.value) || 0,
      npi_stringency_pct: parseFloat(el.npi.value) || 0,
      border_control_pct: parseFloat(el.border.value) || 0,
      simulation_days: maxDays
    };
  }

  async function simulate() {
    el.btnRun.textContent = 'Running...';
    const payload = buildPayload();

    try {
      const res = await fetch(`${BASE_URL}/api/simulate`, {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify(payload)
      });
      if (!res.ok) throw new Error('API Error');
      simResult = await res.json();

      // Sync scrubber bounds
      const actualDays = simResult.metadata.days;
      maxDays = actualDays;
      el.scrubber.max = actualDays;
      if (scrubDay > actualDays || scrubDay === 0) scrubDay = actualDays;
      // Keep scrubDay at end on fresh run unless user paused mid-way
      if (!isPlaying) scrubDay = actualDays;
      el.scrubber.value = scrubDay;
      el.scrubLabel.textContent = `Day ${scrubDay}`;

      // Validate focusedCountryId still exists in results
      if (focusedCountryId && !simResult.countries.some(c => c.id === focusedCountryId)) {
        focusedCountryId = null;
      }

      updateSummaryCards();
      updateComparisonTab();
      updateCountriesTab();
      renderAllVisuals();

      el.status.className = 'status-badge online';
      el.status.textContent = '● C++ Engine Online';
    } catch (err) {
      el.status.className = 'status-badge offline';
      el.status.textContent = '● C++ Engine Offline (Run seir_engine.exe)';
    } finally {
      el.btnRun.textContent = 'Run Simulation';
    }
  }

  function updateSummaryCards() {
    if (!simResult) return;
    const s = simResult.summary;
    const comp = simResult.comparison;

    el.statPeak.textContent = formatCompact(s.peak_infected);
    el.statPeakDay.textContent = `Peak on Day ${s.peak_day}`;

    el.statDeaths.textContent = formatCompact(s.total_fatalities);
    el.statCfr.textContent = `Effective CFR: ${s.effective_cfr_pct}%`;

    el.statAttack.textContent = `${s.attack_rate_pct}%`;
    el.statTotalCases.textContent = `${formatCompact(s.total_cumulative_cases)} cases`;

    el.statCountries.textContent = `${s.countries_affected} / ${s.total_countries}`;
    el.statSpreadRisk.textContent = `Avg Spread Risk: ${s.global_spread_risk_pct}%`;

    el.statCure.textContent = `${comp.estimated_cure_months_min}-${comp.estimated_cure_months_max} mo`;
    el.statOverloadDays.textContent = s.healthcare_overload_days > 0
      ? `${s.healthcare_overload_days} overload days`
      : 'Healthcare within capacity';
  }

  // ==========================================================================
  // World Map SVG Construction & Choropleth Updates
  // ==========================================================================

  function buildWorldMapSvg() {
    if (!worldMap || !worldMap.countries) return;
    const modeledByIso = new Map();
    for (const c of presets.countries) {
      if (c.iso_n3 && c.iso_n3 !== '000') modeledByIso.set(c.iso_n3, c);
    }

    const frag = document.createDocumentFragment();
    mapPathElements.clear();

    for (const feat of worldMap.countries) {
      const path = document.createElementNS('http://www.w3.org/2000/svg', 'path');
      path.setAttribute('d', feat.d);
      path.setAttribute('data-iso', feat.iso);
      path.setAttribute('data-name', feat.name);
      const modeled = modeledByIso.get(feat.iso);
      path.setAttribute('class', modeled ? 'country-path modeled' : 'country-path');

      if (modeled) {
        path.setAttribute('data-cid', modeled.id);
        path.addEventListener('click', () => {
          focusedCountryId = (focusedCountryId === modeled.id) ? null : modeled.id;
          renderAllVisuals();
          updateCountriesTab();
        });
      }

      path.addEventListener('mousemove', e => showMapTooltip(e, feat.iso, feat.name));
      path.addEventListener('mouseleave', () => { el.mapTooltip.style.display = 'none'; });

      mapPathElements.set(feat.iso, path);
      frag.appendChild(path);
    }
    el.mapCountries.innerHTML = '';
    el.mapCountries.appendChild(frag);
  }

  function colorForIntensity(t) {
    // Smooth dark-slate -> amber -> crimson -> violet scale
    const v = Math.max(0, Math.min(1, t));
    if (v <= 0.001) return '#1a2438';
    if (v < 0.35) {
      const k = v / 0.35;
      return lerpColor([30, 41, 59], [245, 158, 11], k);
    }
    if (v < 0.72) {
      const k = (v - 0.35) / 0.37;
      return lerpColor([245, 158, 11], [244, 63, 94], k);
    }
    const k = (v - 0.72) / 0.28;
    return lerpColor([244, 63, 94], [168, 85, 247], k);
  }

  function lerpColor(a, b, t) {
    const r = Math.round(a[0] + (b[0] - a[0]) * t);
    const g = Math.round(a[1] + (b[1] - a[1]) * t);
    const bl = Math.round(a[2] + (b[2] - a[2]) * t);
    return `rgb(${r},${g},${bl})`;
  }

  function getCountryDayTuple(c, day) {
    const idx = Math.max(0, Math.min(c.daily.length - 1, day));
    const arr = c.daily[idx];
    // [S, E, I, R, D, Rt, overloaded, cumulative_cases]
    return {
      S: arr[0], E: arr[1], I: arr[2], R: arr[3], D: arr[4],
      Rt: arr[5], overloaded: arr[6] === 1, cum: arr[7]
    };
  }

  function renderWorldMap() {
    if (!simResult || !worldMap) return;
    const metric = el.mapMetric.value;
    const day = scrubDay;

    // Reset all paths first
    for (const path of mapPathElements.values()) {
      path.style.fill = '';
      path.classList.remove('focused');
    }

    let activeCount = 0;
    const originId = simResult.metadata.origin_country_id;
    const originNode = simResult.countries.find(c => c.id === originId) || simResult.countries[0];
    const [ox, oy] = originNode ? projectLatLon(originNode.lat, originNode.lon) : [500, 240];

    const arcsFrag = document.createDocumentFragment();
    const markersFrag = document.createDocumentFragment();

    // Update legend label
    if (metric === 'active_pct') el.mapLegendMax.textContent = '10%+ Active';
    else if (metric === 'cumulative_pct') el.mapLegendMax.textContent = '60%+ Infected';
    else if (metric === 'deaths') el.mapLegendMax.textContent = 'High Fatalities';
    else el.mapLegendMax.textContent = 'ICU Breached';

    for (const c of simResult.countries) {
      const snap = getCountryDayTuple(c, day);
      const seededByDay = c.arrival_day >= 0 && c.arrival_day <= day;
      if (seededByDay && snap.I > 0) activeCount++;

      const path = mapPathElements.get(c.iso_n3);
      if (path) {
        if (focusedCountryId === c.id) path.classList.add('focused');

        if (!seededByDay) {
          path.style.fill = '#192338';
        } else if (metric === 'active_pct') {
          const pct = (snap.I / Math.max(1, c.population)) * 100;
          path.style.fill = colorForIntensity(Math.pow(Math.min(1, pct / 10.0), 0.55));
        } else if (metric === 'cumulative_pct') {
          const pct = (snap.cum / Math.max(1, c.population)) * 100;
          path.style.fill = colorForIntensity(Math.min(1, pct / 60.0));
        } else if (metric === 'deaths') {
          const dPer100k = (snap.D / Math.max(1, c.population)) * 100000;
          path.style.fill = colorForIntensity(Math.pow(Math.min(1, dPer100k / 400.0), 0.6));
        } else {
          // overload
          path.style.fill = snap.overloaded ? '#ef4444' : '#10b981';
        }
      }

      // Draw spread arc from origin to seeded countries
      const [cx, cy] = projectLatLon(c.lat, c.lon);
      if (seededByDay && originNode && c.id !== originNode.id) {
        const arc = document.createElementNS('http://www.w3.org/2000/svg', 'path');
        const mx = (ox + cx) / 2;
        const my = Math.min(oy, cy) - Math.min(55, Math.hypot(cx - ox, cy - oy) * 0.18);
        arc.setAttribute('d', `M${ox.toFixed(1)},${oy.toFixed(1)} Q${mx.toFixed(1)},${my.toFixed(1)} ${cx.toFixed(1)},${cy.toFixed(1)}`);
        arc.setAttribute('class', 'spread-arc');
        arcsFrag.appendChild(arc);
      }

      if (c.id === originNode?.id) {
        const dot = document.createElementNS('http://www.w3.org/2000/svg', 'circle');
        dot.setAttribute('cx', cx);
        dot.setAttribute('cy', cy);
        dot.setAttribute('r', '5');
        dot.setAttribute('class', 'marker-origin');
        markersFrag.appendChild(dot);
      }

      if (seededByDay && snap.overloaded) {
        const ring = document.createElementNS('http://www.w3.org/2000/svg', 'circle');
        ring.setAttribute('cx', cx);
        ring.setAttribute('cy', cy);
        ring.setAttribute('r', '8');
        ring.setAttribute('class', 'marker-overload');
        markersFrag.appendChild(ring);
      }
    }

    el.mapArcs.innerHTML = '';
    el.mapArcs.appendChild(arcsFrag);
    el.mapMarkers.innerHTML = '';
    el.mapMarkers.appendChild(markersFrag);

    el.mapDayStatus.textContent = `Day ${day} · ${activeCount} / ${simResult.countries.length} nations active`;
  }

  function showMapTooltip(e, iso, fallbackName) {
    if (!simResult) return;
    const rect = el.mapSvg.getBoundingClientRect();
    const c = simResult.countries.find(x => x.iso_n3 === iso);

    el.mapTooltip.style.display = 'block';
    el.mapTooltip.style.left = `${Math.min(e.clientX - rect.left + 14, rect.width - 215)}px`;
    el.mapTooltip.style.top = `${Math.max(10, e.clientY - rect.top - 30)}px`;

    if (!c) {
      el.mapTooltip.innerHTML = `<strong>${escapeHtml(fallbackName)}</strong><br>Background region (not in 20-nation preset matrix)`;
      return;
    }

    const snap = getCountryDayTuple(c, scrubDay);
    const statusText = c.arrival_day < 0
      ? 'Not seeded'
      : (c.arrival_day === 0 ? 'Origin (Day 0)' : `Seeded Day ${c.arrival_day}`);
    const overloadStr = snap.overloaded ? '<span style="color:#fb7185">OVERLOADED</span>' : 'Within Capacity';

    el.mapTooltip.innerHTML = `
      <strong>${escapeHtml(c.name)}</strong> (${escapeHtml(c.climate)})<br>
      Status: ${statusText} · Rt: ${snap.Rt}<br>
      Active I: ${formatCompact(snap.I)} · Deaths: ${formatCompact(snap.D)}<br>
      Cumulative: ${formatCompact(snap.cum)} (${((snap.cum / c.population) * 100).toFixed(2)}%)<br>
      Sanitation: ${c.sanitation_pct}% · Beds/1k: ${c.beds_per_1000}<br>
      Spread Risk: ${c.spreading_chance_pct}% · ${overloadStr}
    `;
  }

  // ==========================================================================
  // SEIRD Timeline Canvas Chart (Global Aggregate or Focused Country)
  // ==========================================================================

  function getActiveSeries() {
    if (!simResult) return { timeline: [], pop: 1, beds: 0, label: 'Global Aggregate' };
    if (focusedCountryId) {
      const c = simResult.countries.find(x => x.id === focusedCountryId);
      if (c) {
        return {
          timeline: c.daily.map((arr, day) => ({
            day, S: arr[0], E: arr[1], I: arr[2], R: arr[3], D: arr[4], Rt: arr[5]
          })),
          pop: c.population,
          beds: (c.population * c.beds_per_1000) / 1000,
          label: `${c.name} (Sanitation ${c.sanitation_pct}%, Eff R₀ ${c.effective_r0})`
        };
      }
    }
    const totalPop = simResult.countries.reduce((acc, c) => acc + c.population, 0);
    const totalBeds = simResult.countries.reduce((acc, c) => acc + (c.population * c.beds_per_1000) / 1000, 0);
    return {
      timeline: simResult.timeline,
      pop: totalPop || 1,
      beds: totalBeds,
      label: simResult.countries.length > 1 ? 'Global Aggregate (20 nations)' : simResult.countries[0]?.name || 'Region'
    };
  }

  function renderChart() {
    const canvas = el.canvas;
    const ctx = canvas.getContext('2d');
    const dpr = window.devicePixelRatio || 1;
    const rect = canvas.getBoundingClientRect();
    canvas.width = rect.width * dpr;
    canvas.height = rect.height * dpr;
    ctx.scale(dpr, dpr);

    const w = rect.width, h = rect.height;
    const padL = 62, padR = 20, padT = 18, padB = 28;
    const plotW = w - padL - padR, plotH = h - padT - padB;
    ctx.clearRect(0, 0, w, h);

    const series = getActiveSeries();
    el.chartFocusTitle.textContent = `SEIRD Dynamics — ${series.label}`;
    el.btnClearFocus.classList.toggle('hidden', !focusedCountryId);

    const tl = series.timeline;
    if (!tl.length) return;

    const maxY = series.pop;
    const getX = d => padL + (d / Math.max(1, maxDays)) * plotW;
    const getY = v => isLog
      ? padT + plotH - (Math.log10(Math.max(1, v)) / Math.log10(Math.max(10, maxY))) * plotH
      : padT + plotH - (v / maxY) * plotH;

    // Grid
    ctx.strokeStyle = 'rgba(255,255,255,0.06)';
    ctx.fillStyle = '#64748b';
    ctx.font = '10px monospace';
    ctx.textAlign = 'right';
    for (let i = 0; i <= 4; i++) {
      const yVal = (maxY / 4) * i;
      const yPos = getY(yVal);
      ctx.beginPath();
      ctx.moveTo(padL, yPos);
      ctx.lineTo(w - padR, yPos);
      ctx.stroke();
      ctx.fillText(formatCompact(yVal), padL - 8, yPos + 3);
    }

    // Bed limit line
    const bedY = getY(series.beds);
    ctx.save();
    ctx.setLineDash([4, 4]);
    ctx.strokeStyle = '#ef4444';
    ctx.beginPath();
    ctx.moveTo(padL, bedY);
    ctx.lineTo(w - padR, bedY);
    ctx.stroke();
    ctx.restore();

    // Curves up to scrubDay
    const limit = Math.min(tl.length, scrubDay + 1);
    const drawCurve = (key, color) => {
      ctx.beginPath();
      ctx.strokeStyle = color;
      ctx.lineWidth = 2;
      for (let i = 0; i < limit; i++) {
        const x = getX(tl[i].day);
        const y = getY(tl[i][key]);
        if (i === 0) ctx.moveTo(x, y);
        else ctx.lineTo(x, y);
      }
      ctx.stroke();
    };

    drawCurve('S', '#38bdf8');
    drawCurve('R', '#10b981');
    drawCurve('E', '#f59e0b');
    drawCurve('I', '#f43f5e');
    drawCurve('D', '#a855f7');

    // Scrubber cursor line
    const sx = getX(scrubDay);
    ctx.save();
    ctx.strokeStyle = 'rgba(255,255,255,0.25)';
    ctx.beginPath();
    ctx.moveTo(sx, padT);
    ctx.lineTo(sx, padT + plotH);
    ctx.stroke();
    ctx.restore();
  }

  function renderAllVisuals() {
    renderWorldMap();
    renderChart();
  }

  // ==========================================================================
  // Tabs: Comparison, Country Matrix, Manual Disease Lookup
  // ==========================================================================

  function updateComparisonTab() {
    if (!simResult) return;
    const c = simResult.comparison;

    el.anaOverallName.textContent = c.closest_overall_name || '--';
    el.anaOverallPct.textContent = `${c.closest_overall_pct}% rule-based similarity`;

    el.anaSpreadName.textContent = c.spreads_like_name || '--';
    el.anaSpreadSub.textContent = `Reference R₀ = ${c.spreads_like_r0}`;

    el.anaKillName.textContent = c.kills_like_name || '--';
    el.anaKillSub.textContent = `Reference CFR = ${c.kills_like_cfr}%`;

    el.anaStealthName.textContent = c.stealth_like_name || '--';
    el.anaStealthSub.textContent = `Asymptomatic = ${c.stealth_like_asymp}%`;

    el.cureSummaryText.textContent = c.cure_estimate_summary;

    el.interventionsList.innerHTML = c.recommended_interventions.map(rec =>
      `<li>${escapeHtml(rec)}</li>`
    ).join('');

    el.compareTableBody.innerHTML = c.top_matches.map(m => `
      <tr>
        <td><strong>${escapeHtml(m.name)}</strong><br><span style="color:var(--text-muted)">${escapeHtml(m.pathogen_type)} · ${escapeHtml(m.transmission_mode)}</span></td>
        <td><span class="badge">${m.similarity_pct}%</span></td>
        <td>${m.r0}</td>
        <td>${m.base_cfr_pct}%</td>
        <td>${escapeHtml(m.cure_status)} (${m.historical_dev_months} mo)</td>
        <td><button class="btn-sm" data-load-disease="${escapeHtml(m.id)}">Load</button></td>
      </tr>
    `).join('');

    el.compareTableBody.querySelectorAll('[data-load-disease]').forEach(btn => {
      btn.addEventListener('click', e => {
        e.stopPropagation();
        applyDiseasePreset(btn.getAttribute('data-load-disease'), true);
      });
    });
  }

  function updateCountriesTab() {
    if (!simResult) return;
    const focusId = focusedCountryId || simResult.metadata.origin_country_id;
    const focused = simResult.countries.find(c => c.id === focusId) || simResult.countries[0];

    if (focused) {
      el.countryModifierBanner.innerHTML = `
        <span><strong>Condition Impact (${escapeHtml(focused.name)}):</strong></span>
        <span>Sanitation Mod: <strong>${focused.sanitation_modifier}×</strong> (${focused.sanitation_pct}% clean water/WASH)</span>
        <span>Climate Mod: <strong>${focused.climate_modifier}×</strong> (${escapeHtml(focused.climate)})</span>
        <span>Living/Crowding Mod: <strong>${focused.living_modifier}×</strong></span>
        <span>Effective Local R₀: <strong>${focused.effective_r0}</strong></span>
      `;
    }

    const sorted = [...simResult.countries].sort((a, b) => {
      if (a.arrival_day < 0 && b.arrival_day >= 0) return 1;
      if (b.arrival_day < 0 && a.arrival_day >= 0) return -1;
      if (a.arrival_day !== b.arrival_day) return a.arrival_day - b.arrival_day;
      return b.total_cumulative_cases - a.total_cumulative_cases;
    });

    el.countriesTableBody.innerHTML = sorted.map(c => {
      const arrival = c.arrival_day < 0 ? 'Unreached' : (c.arrival_day === 0 ? 'Origin (D0)' : `Day ${c.arrival_day}`);
      const overloadChip = c.healthcare_overload_days > 0
        ? `<span class="status-chip chip-bad">${c.healthcare_overload_days}d breach</span>`
        : `<span class="status-chip chip-ok">OK</span>`;
      const isSelected = focusedCountryId === c.id ? 'selected-row' : '';
      return `
        <tr class="${isSelected}" data-focus-country="${escapeHtml(c.id)}">
          <td><strong>${escapeHtml(c.name)}</strong></td>
          <td>${arrival}</td>
          <td>${c.spreading_chance_pct}%</td>
          <td>${c.sanitation_pct}%</td>
          <td>${escapeHtml(c.climate)}</td>
          <td>${c.beds_per_1000}</td>
          <td>${c.effective_r0}</td>
          <td>${formatCompact(c.peak_infected)}</td>
          <td>${formatCompact(c.total_fatalities)}</td>
          <td>${c.attack_rate_pct}%</td>
          <td>${overloadChip}</td>
        </tr>
      `;
    }).join('');

    el.countriesTableBody.querySelectorAll('[data-focus-country]').forEach(row => {
      row.addEventListener('click', () => {
        const id = row.getAttribute('data-focus-country');
        focusedCountryId = (focusedCountryId === id) ? null : id;
        renderAllVisuals();
        updateCountriesTab();
      });
    });
  }

  function renderLookupLibrary() {
    const query = (el.lookupSearch.value || '').trim().toLowerCase();
    const pathFilter = el.lookupPathogen.value;
    const txFilter = el.lookupTx.value;

    const list = presets.diseases.filter(d => {
      if (d.id === 'custom') return false;
      if (pathFilter !== 'all' && d.pathogen_type !== pathFilter) return false;
      if (txFilter !== 'all' && d.transmission_mode !== txFilter) return false;
      if (query) {
        const hay = `${d.name} ${d.clinical_summary} ${d.key_interventions} ${d.cure_status}`.toLowerCase();
        if (!hay.includes(query)) return false;
      }
      return true;
    });

    el.lookupCardsGrid.innerHTML = list.map(d => `
      <div class="lookup-card">
        <div class="lookup-head">
          <div class="lookup-title">${escapeHtml(d.name)}</div>
          <span class="status-chip ${d.vaccine_available ? 'chip-ok' : 'chip-warn'}">${escapeHtml(d.cure_status)}</span>
        </div>
        <div class="lookup-meta">
          <span>${escapeHtml(d.pathogen_type)}</span>·
          <span>${escapeHtml(d.transmission_mode)}</span>·
          <span>Dev: ${d.historical_dev_months} mo</span>
        </div>
        <div class="lookup-stats">
          <div>R₀: ${d.r0}</div>
          <div>CFR: ${d.base_cfr_pct}%</div>
          <div>Inc: ${d.incubation_days}d</div>
          <div>Inf: ${d.infectious_days}d</div>
          <div>Asymp: ${d.asymptomatic_pct}%</div>
          <div>Res: ${d.drug_resistance_pct}%</div>
        </div>
        <p class="lookup-summary">${escapeHtml(d.clinical_summary)}</p>
        <p class="lookup-summary"><strong>Interventions:</strong> ${escapeHtml(d.key_interventions)}</p>
        <div class="lookup-actions">
          <span class="card-sub">Mutation: ${escapeHtml(d.mutation_rate)}</span>
          <button class="btn-sm" data-use-preset="${escapeHtml(d.id)}">Load into Simulator</button>
        </div>
      </div>
    `).join('');

    el.lookupCardsGrid.querySelectorAll('[data-use-preset]').forEach(btn => {
      btn.addEventListener('click', () => {
        applyDiseasePreset(btn.getAttribute('data-use-preset'), true);
      });
    });
  }

  // ==========================================================================
  // Event Wiring
  // ==========================================================================

  // Hover Tooltip on SEIRD Chart
  el.canvas.addEventListener('mousemove', e => {
    const series = getActiveSeries();
    if (!series.timeline.length) return;
    const rect = el.canvas.getBoundingClientRect();
    const x = e.clientX - rect.left - 62;
    const plotW = rect.width - 82;
    if (x < 0 || x > plotW) { el.tooltip.style.display = 'none'; return; }

    const day = Math.min(series.timeline.length - 1, Math.max(0, Math.round((x / plotW) * maxDays)));
    const pt = series.timeline[day];
    if (!pt) return;

    el.tooltip.style.display = 'block';
    el.tooltip.style.left = `${Math.min(e.clientX - rect.left + 15, rect.width - 175)}px`;
    el.tooltip.style.top = `${Math.max(10, e.clientY - rect.top - 40)}px`;
    el.tooltip.innerHTML = `Day ${pt.day} (Rt: ${pt.Rt})<br>Infected: ${formatNum(pt.I)}<br>Recovered: ${formatNum(pt.R)}<br>Deaths: ${formatNum(pt.D)}`;
  });
  el.canvas.addEventListener('mouseleave', () => { el.tooltip.style.display = 'none'; });

  // Animation Controls
  function stopAnim() {
    isPlaying = false;
    clearInterval(animTimer);
    el.btnPlay.textContent = '▶';
  }

  el.btnPlay.addEventListener('click', () => {
    if (isPlaying) {
      stopAnim();
    } else {
      isPlaying = true;
      el.btnPlay.textContent = '⏸';
      if (scrubDay >= maxDays) scrubDay = 0;
      const delay = parseInt(el.playSpeed.value, 10) || 20;
      animTimer = setInterval(() => {
        scrubDay++;
        if (scrubDay > maxDays) {
          scrubDay = maxDays;
          stopAnim();
        }
        el.scrubber.value = scrubDay;
        el.scrubLabel.textContent = `Day ${scrubDay}`;
        renderAllVisuals();
      }, delay);
    }
  });

  el.scrubber.addEventListener('input', e => {
    stopAnim();
    scrubDay = parseInt(e.target.value, 10);
    el.scrubLabel.textContent = `Day ${scrubDay}`;
    renderAllVisuals();
  });

  el.mapMetric.addEventListener('change', renderWorldMap);
  el.btnResetMap.addEventListener('click', () => {
    focusedCountryId = null;
    renderAllVisuals();
    updateCountriesTab();
  });
  el.btnClearFocus.addEventListener('click', () => {
    focusedCountryId = null;
    renderAllVisuals();
    updateCountriesTab();
  });

  el.btnScale.addEventListener('click', () => {
    isLog = !isLog;
    el.btnScale.textContent = isLog ? 'Log Scale' : 'Linear Scale';
    renderChart();
  });

  // Tab switching
  document.querySelectorAll('.tab-btn').forEach(btn => {
    btn.addEventListener('click', () => {
      document.querySelectorAll('.tab-btn').forEach(b => b.classList.remove('active'));
      document.querySelectorAll('.tab-content').forEach(c => c.classList.remove('active'));
      btn.classList.add('active');
      $(btn.getAttribute('data-tab')).classList.add('active');
    });
  });

  // Bind sliders
  const bindSlider = (input, badge, suffix = '') => {
    input.addEventListener('input', () => {
      badge.textContent = input.value + suffix;
      scheduleSimulate();
    });
  };
  bindSlider(el.r0, el.valR0);
  bindSlider(el.inc, el.valInc);
  bindSlider(el.inf, el.valInf);
  bindSlider(el.cfr, el.valCfr, '%');
  bindSlider(el.severe, el.valSevere, '%');
  bindSlider(el.asymp, el.valAsymp, '%');
  bindSlider(el.res, el.valRes, '%');

  bindSlider(el.sanitation, el.valSanitation, '%');
  bindSlider(el.crowding, el.valCrowding);
  bindSlider(el.contact, el.valContact);
  bindSlider(el.beds, el.valBeds);
  bindSlider(el.healthcare, el.valHealthcare);
  bindSlider(el.travel, el.valTravel);

  bindSlider(el.vaccine, el.valVaccine, '%');
  bindSlider(el.npi, el.valNpi, '%');
  bindSlider(el.border, el.valBorder, '%');

  el.disease.addEventListener('change', e => applyDiseasePreset(e.target.value, true));
  el.country.addEventListener('change', e => applyCountryPreset(e.target.value, true));

  el.overrideToggle.addEventListener('change', () => {
    el.conditionBox.classList.toggle('locked', !el.overrideToggle.checked);
    scheduleSimulate();
  });

  [el.pathogen, el.tx, el.climate, el.days, el.multiCountry].forEach(ctrl => {
    ctrl.addEventListener('change', scheduleSimulate);
  });
  [el.pop, el.medianAge, el.initial].forEach(ctrl => {
    ctrl.addEventListener('change', scheduleSimulate);
  });

  el.lookupSearch.addEventListener('input', renderLookupLibrary);
  el.lookupPathogen.addEventListener('change', renderLookupLibrary);
  el.lookupTx.addEventListener('change', renderLookupLibrary);

  el.btnRun.addEventListener('click', simulate);
  window.addEventListener('resize', renderChart);

  init();
})();
