// Recommended brewing temperatures, always stored in °C.
// 0 means "no temperature"; a high value of 0 means "same as low".

var MIN_C = 60;
var MAX_C = 100;

// A temperature written in the old free text, e.g. "1 tsp, 80-85 °C".
var PATTERN = /[,;]?\s*(\d{2,3})(?:\s*[-–]\s*(\d{2,3}))?\s*°\s*C\b/i;

function valid(c) {
  return c >= MIN_C && c <= MAX_C;
}

// Returns {content, low, high} with the temperature taken out of the text,
// or null when the text holds no temperature we can read.
function extract(text) {
  var match = PATTERN.exec(String(text || ''));
  if (!match) {
    return null;
  }
  var low = parseInt(match[1], 10);
  var high = match[2] ? parseInt(match[2], 10) : 0;
  if (!valid(low) || (high && !valid(high))) {
    return null;
  }
  if (high && high < low) {
    var swap = low; low = high; high = swap;
  }
  if (high === low) {
    high = 0;
  }
  var content = (text.slice(0, match.index) + text.slice(match.index + match[0].length))
    .replace(/^[\s,;]+|[\s,;]+$/g, '');
  return { content: content, low: low, high: high };
}

// Cleans the two values chosen on the settings page.
function normalize(low, high) {
  low = parseInt(low, 10) || 0;
  high = parseInt(high, 10) || 0;
  if (!valid(low)) { low = 0; }
  if (!valid(high)) { high = 0; }
  if (!low && high) { low = high; high = 0; }
  if (high && high < low) { var swap = low; low = high; high = swap; }
  if (high === low) { high = 0; }
  return { low: low, high: high };
}

function toF(c) {
  return Math.round(c * 9 / 5 + 32);
}

module.exports = {
  MIN_C: MIN_C,
  MAX_C: MAX_C,
  extract: extract,
  normalize: normalize,
  toF: toF
};
