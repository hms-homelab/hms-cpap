// chart.js/auto, not chart.js: the tooltip and the elements must be
// registered before their defaults can be set.
import Chart from 'chart.js/auto';

/**
 * Every chart's hover, as CpapDash's charts behave: hovering (or touching)
 * anywhere above a date shows that date's values, every series at once,
 * rounded, and lights that date's points (larger, ringed) and bars (outlined).
 * Chart.js's own default only answers a pointer exactly on a 2 to 3 px point,
 * so the trend charts' tooltips practically never showed. A chart that sets
 * its own interaction (Compare, a night's signals) keeps it, and one that
 * turns the tooltip off (the gauges) stays off.
 *
 * Applied once, on import, by the modules that draw charts: importing it from
 * the app's entry would put Chart.js in the first download.
 */
let applied = false;

export function applyChartDefaults(): void {
  if (applied) return;
  applied = true;
  Chart.defaults.interaction.mode = 'index';
  Chart.defaults.interaction.intersect = false;

  const tip = Chart.defaults.plugins.tooltip;
  if (!tip) return;
  tip.backgroundColor = 'rgba(20, 25, 37, 0.95)';
  tip.borderColor = '#333';
  tip.borderWidth = 1;
  tip.titleColor = '#e0e0e0';
  tip.bodyColor = '#ccc';
  tip.padding = 8;
  tip.boxPadding = 4;
  tip.callbacks.label = (ctx: any) => {
    const v = ctx.parsed?.y ?? ctx.parsed;
    const shown = typeof v === 'number' ? String(Math.round(v * 100) / 100) : String(v ?? '');
    return ctx.dataset?.label ? `${ctx.dataset.label}: ${shown}` : shown;
  };

  // The hovered date's points grow and get a white ring; its bars get a white outline.
  const point = Chart.defaults.elements.point as any;
  point.hoverRadius = 6;
  point.hoverBorderWidth = 2;
  point.hoverBorderColor = '#ffffff';
  point.hitRadius = 8;
  const bar = Chart.defaults.elements.bar as any;
  bar.hoverBorderWidth = 2;
  bar.hoverBorderColor = '#ffffff';
}

applyChartDefaults();
