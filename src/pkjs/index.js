var Clay = require('@rebble/clay');
var clayConfig = require('./config');
var getDefaults = require('./defaults');
var i18n = require('./i18n');
var temperature = require('./temperature');
var defaults = [];
var customClay = require('./custom-clay');
var clay;

function val(s, k) {
  var x = s[k];
  return (x && typeof x === 'object' && 'value' in x) ? x.value : x;
}

var msg_queue = [];

function msg_ack() {
  msg_queue.shift();
  sendMessages();
}

function msg_nak() {
  sendMessages();
}

function sendMessages() {
  if (msg_queue.length > 0) {
    Pebble.sendAppMessage(msg_queue[0], msg_ack, msg_nak);
  }
}

function defaultTeaColor(name) {
  var text = String(name || '').toLowerCase();
  if(text.indexOf('blanc') >= 0 || text.indexOf('white') >= 0) return 0;
  if(text.indexOf('vert') >= 0 || text.indexOf('green') >= 0) return 1;
  if(text.indexOf('oolong') >= 0) return 3;
  if(text.indexOf('tisane') >= 0 || text.indexOf('herbal') >= 0) return 4;
  return 2;
}

function teaColor(tea) {
  var color = parseInt(tea[5], 10);
  return color >= 0 && color <= 4 ? color : defaultTeaColor(tea[1]);
}

function defaultTeas() {
  var teas = [];
  defaults.forEach(function(t) {
    if (t.enabled) {
      teas.push([true, t.name, t.content, t.min * 4, t.max * 4, t.color,
        t.tempLow, t.tempHigh]);
    }
  });
  return teas;
}

// Before 1.2.0 the temperature was part of the preparation text, e.g.
// "1 tsp, 85 °C". Move it to its own setting, once, in both the settings
// page's saved values and the teas sent to the watch.
function migrateTemperatures() {
  if (localStorage.getItem('temperatureMigrated') === '1') {
    return;
  }

  var settings = null;
  try {
    settings = JSON.parse(localStorage.getItem('clay-settings'));
  } catch (e) {
    settings = null;
  }
  if (settings) {
    for (var n = 1; n <= 7; n++) {
      var key = 'tea' + n;
      if (typeof settings[key + 'Content'] !== 'string' ||
          settings[key + 'TempLow'] !== undefined) {
        continue;
      }
      var found = temperature.extract(settings[key + 'Content']);
      settings[key + 'TempLow'] = String(found ? found.low : 0);
      settings[key + 'TempHigh'] = String(found ? found.high : 0);
      if (found) {
        settings[key + 'Content'] = found.content;
      }
    }
    localStorage.setItem('clay-settings', JSON.stringify(settings));
  }

  var config = localStorage.getItem('config');
  if (config && config !== 'CANCELLED') {
    try {
      var teas = JSON.parse(config);
      teas.forEach(function(tea) {
        if (tea.length >= 8) {
          return;
        }
        var found = temperature.extract(tea[2]);
        if (found) {
          tea[2] = found.content;
        }
        tea[6] = found ? found.low : 0;
        tea[7] = found ? found.high : 0;
      });
      localStorage.setItem('config', JSON.stringify(teas));
    } catch (e) {
      console.log('Temperature migration skipped: ' + e);
    }
  }

  localStorage.setItem('temperatureMigrated', '1');
}

Pebble.addEventListener('ready', function() {
  migrateTemperatures();
  defaults = getDefaults();
  clay = new Clay(clayConfig(), customClay, { autoHandleEvents: false });
  var config = localStorage.getItem('config');

  if (!config || config === 'CANCELLED') {
    config = JSON.stringify(defaultTeas());
    localStorage.setItem('config', config);
  }

  updateMenu(config);
});

Pebble.addEventListener('appmessage', function() {
  updateMenu(localStorage.getItem('config'));
});

function updateMenu(config) {
  var teas = JSON.parse(config);

  msg_queue.push({
    0: 's',
    9: localStorage.getItem('soundEnabled') === '1' ? 1 : 0,
    10: localStorage.getItem('steamEnabled') === '0' ? 0 : 1
  });

  msg_queue.push({
    0: 't',
    8: localStorage.getItem('themeLight') === '1' ? 1 : 0,
    13: localStorage.getItem('fahrenheit') === '1' ? 1 : 0,
    14: localStorage.getItem('timerRing') === '0' ? 0 : 1
  });
  var count = 0;
  var i;

  for (i = 0; i < teas.length; i++) {
    if (teas[i][0]) {
      count++;
    }
  }

  var idx = 0;
  for (i = 0; i < teas.length; i++) {
    if (teas[i][0]) {
      msg_queue.push({
        0: 'u',
        1: idx,
        2: count,
        3: teas[i][1],
        4: teas[i][2],
        5: teas[i][3],
        6: teas[i][4],
        7: teaColor(teas[i]),
        11: parseInt(teas[i][6], 10) || 0,
        12: parseInt(teas[i][7], 10) || 0
      });
      idx++;
    }
  }

  sendMessages();
}

Pebble.addEventListener('showConfiguration', function() {
  defaults = getDefaults();
  clay = new Clay(clayConfig(), customClay, { autoHandleEvents: false });
  var url = clay.generateUrl();
  Pebble.openURL(url);
});

Pebble.addEventListener('webviewclosed', function(e) {
  if (!e || !e.response) {
    return;
  }

  // Mémoriser les champs pour la prochaine ouverture de Clay.
  clay.getSettings(e.response, false);

  var settings = JSON.parse(decodeURIComponent(e.response));

  var soundValue = val(settings, 'soundEnabled');
  if (soundValue !== undefined) {
    var soundOn = soundValue === true || soundValue === 1 ||
      soundValue === '1' || soundValue === 'true';
    localStorage.setItem('soundEnabled', soundOn ? '1' : '0');
  }

  var steamValue = val(settings, 'steamEnabled');
  if (steamValue !== undefined) {
    var steamOn = steamValue === true || steamValue === 1 ||
      steamValue === '1' || steamValue === 'true';
    localStorage.setItem('steamEnabled', steamOn ? '1' : '0');
  }

  var themeValue = val(settings, 'themeLight');
  if (themeValue !== undefined) {
    var isLight = themeValue === true || themeValue === 1 ||
      themeValue === '1' || themeValue === 'true';
    localStorage.setItem('themeLight', isLight ? '1' : '0');
  }
  var fahrenheitValue = val(settings, 'temperatureFahrenheit');
  if (fahrenheitValue !== undefined) {
    var isFahrenheit = fahrenheitValue === true || fahrenheitValue === 1 ||
      fahrenheitValue === '1' || fahrenheitValue === 'true';
    localStorage.setItem('fahrenheit', isFahrenheit ? '1' : '0');
  }
  var ringValue = val(settings, 'timerRing');
  if (ringValue !== undefined) {
    var ringOn = ringValue === true || ringValue === 1 ||
      ringValue === '1' || ringValue === 'true';
    localStorage.setItem('timerRing', ringOn ? '1' : '0');
  }
  var teas = [];

  for (var i = 1; i <= defaults.length; i++) {
    if (val(settings, 'tea' + i + 'Enabled')) {
      var minMinutes = parseFloat(val(settings, 'tea' + i + 'Min')) || 3;
      minMinutes = Math.min(15, Math.max(0.5, Math.round(minMinutes * 2) / 2));
      var maxMinutes = parseFloat(val(settings, 'tea' + i + 'Max')) || 5;
      maxMinutes = Math.min(15, Math.max(0.5, Math.round(maxMinutes * 2) / 2));

      if (maxMinutes < minMinutes) {
        maxMinutes = minMinutes;
      }

      var temp = temperature.normalize(
        val(settings, 'tea' + i + 'TempLow'),
        val(settings, 'tea' + i + 'TempHigh'));

      teas.push([
        true,
        val(settings, 'tea' + i + 'Name') || (i18n.get().tea + ' ' + i),
        val(settings, 'tea' + i + 'Content') || '',
        minMinutes * 4,
        maxMinutes * 4,
        parseInt(val(settings, 'tea' + i + 'Color'), 10),
        temp.low,
        temp.high
      ]);
    }
  }

  if (teas.length === 0) {
    teas = defaultTeas();
  }

  localStorage.setItem('config', JSON.stringify(teas));
  updateMenu(JSON.stringify(teas));
});
