var i18n = require('./i18n');

module.exports = function() {
  var t = i18n.get();
  // Recommended temperatures in °C; a high of 0 means a single value.
  var lows = [80, 85, 82, 97, 85, 85, 97];
  var highs = [85, 0, 0, 0, 0, 97, 0];
  var minimums = [1, 3, 2, 3, 3, 3, 5];
  var maximums = [3, 3, 3, 5, 3, 5, 7];
  var colors = [0, 1, 1, 2, 2, 3, 4];
  var teas = [];

  for (var i = 0; i < 7; i++) {
    teas.push({
      name: t.teaNames[i],
      content: t.spoons[(i === 0 || i === 6) ? 0 : 1],
      tempLow: lows[i],
      tempHigh: highs[i],
      min: minimums[i],
      max: maximums[i],
      enabled: i >= 2,
      color: colors[i]
    });
  }
  return teas;
};
