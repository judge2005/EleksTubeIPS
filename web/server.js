#!/usr/bin/env node

/*
 * A test server
 */
'use strict';

var expressStaticGzip = require("express-static-gzip");
var express = require('express');
var http = require('http');
var ws = require('ws');
var multiparty = require('multiparty');

var app = new express();

var server = http.createServer(app);

var wss = new ws.Server({ server });

var wssConn;

app.use(function(req, res, next) {
    console.log(req.originalUrl);
    next();
});

app.use(expressStaticGzip("src"));

var uploadHandler = function (req, res) {
	var form = new multiparty.Form();
	
    form.parse(req, function(err, fields, files) {
		var status = 500;
		var msg = 'Upload failed';

		if (files.file[0] != 'undefined') {
			var fileName = files.file[0].originalFilename;
			var key = fileName.substring(0, fileName.indexOf('.'));
			console.log(fileName);
			state['3']['face_files'][key] = fileName;
			setTimeout(function sendUpdate() {
				sendFacesValues(wssConn);
			}, 200);			

			status = 200;
			msg = 'File uploaded';
		}

		res.status(status).send(msg);
    });
}

app.post('/upload_face', uploadHandler);

app.use('/delete_face/', function (req, res) {
	console.log(req.path);
	if (req.method == 'DELETE') {
		if ('/blue_ribbon.tar.gz' == req.path) {
			res.send('File deleted');
			delete state['3']['face_files']['blue_ribbon'];
			setTimeout(function sendUpdate() {
				sendFacesValues(wssConn);
			}, 200);			
		} else {
			res.status(500).send("Delete failed");
		}
	} else {
		res.status(500).send("Unknown request");
	}
});

var pages = {
		"type":"sv.init.menu",
		"value": [
			{"1": { "url" : "clock.html", "title" : "Clock" }},
			{"2": { "url" : "leds.html", "title" : "LEDs" }},
			{"3": { "url" : "faces.html", "title" : "Files" }},
			{"7": { "url" : "weather.html", "title" : "Weather" }},
			{"8": { "url" : "matrix.html", "title" : "Screen Saver" }},
			{"4": { "url" : "mqtt.html", "title" : "MQTT" }},
			{"6": { "url" : "network.html", "title" : "Network"}},
			{"5": { "url" : "info.html", "title" : "Info" }}
		]
	}

var secrets = ['web_password', 'ap_password', 'mqtt_password', 'weather_token'];
var redactSecrets = false;

var redactSecretValues = function(values) {
	if (!redactSecrets) {
		return values;
	}

	if (Array.isArray(values)) {
		return values.map(redactSecretValues);
	}

	if (values !== null && typeof values === 'object') {
		var redacted = {};
		Object.keys(values).forEach(function(key) {
			var value = values[key];
			var isSecret = secrets.indexOf(key) !== -1;
			var hasValue = typeof value === 'string' ? value.length > 0 : value !== null && typeof value !== 'undefined';
			redacted[key] = isSecret && hasValue
				? '*******'
				: redactSecretValues(value);
		});
		return redacted;
	}

	return values;
}

var sendValues = function(conn, type, values) {
	var json = JSON.stringify({
		type: type,
		value: redactSecretValues(values)
	});
	console.log(json);
	conn.send(json);
}

var sendPages = function(conn) {
	var json = JSON.stringify(pages);
	conn.send(json);
	console.log(json);
}

var sendClockValues = function(conn) {
	sendValues(conn, 'sv.init.clock', state[1]);
}

var sendLEDValues = function(conn) {
	sendValues(conn, 'sv.init.leds', state[2]);
}

var sendFacesValues = function(conn) {
	sendValues(conn, 'sv.init.faces', state[3]);
}

var sendWeatherValues = function(conn) {
	sendValues(conn, 'sv.init.weather', state[7]);
}

var sendInfoValues = function(conn) {
	sendValues(conn, 'sv.init.info', state[5]);
}

var sendMQTTValues = function(conn) {
	sendValues(conn, 'sv.init.mqtt', state[4]);
}

var sendNetwork = function(conn) {
	sendValues(conn, 'sv.init.network', state[6]);
}

var sendMatrix = function(conn) {
	sendValues(conn, 'sv.init.matrix', state[8]);
}

var state = {
	"1": {
		'time_or_date':  1,
		'date_format':  1,
		'time_format':  true,
		'leading_zero': false,
		'display_on':  10,
		'display_off':  20,
		'dimming': 1,
		'four_digit_display': 2,
		'brightness_config': 200,
		'display_cycle': 30,
		'set_icon_clock': 'Foo'
	},
	"2": {
		'led_pattern': 3,
		'breath_per_min': 7,
		'led_hue': 255,
		'led_saturation': 200,
		'led_value': 210,
		'set_icon_leds': 'Bar'
	},
	"3": {
		'set_icon_faces': 'Bletch',
		'clock_face': 'divergence',
		'weather_icons': 'yahoo',
		'face_files' : {
			'blue_ribbon': 'blue_ribbon.tar.gz',
			'divergence': 'divergence.tar.gz',
			'dots': 'dots.tar.gz'
		},
		'file_set':'faces',	// Deliberately out of order
		'set_icon_weather': 'Bletch'
	},
	"4": {
		'mqtt_host' : "",
		'mqtt_port' : 1883,
		'mqtt_user' : "",
		'mqtt_password' : ""
	},
	"5": {
		'description' : "IPSTube Clock With Hardware Dimming, Replacement Firmware",
		'esp_boot_version' : "1234",
		'esp_free_heap' : "5678",
		'esp_free_iram_heap' : "9012",
		'esp_sketch_size' : "90123",
		'esp_sketch_space' : "4567",
		'esp_flash_size' : "8901",
		'esp_chip_id' : "chip id",
		'wifi_ip_address' : "192.168.1.1",
		'wifi_mac_address' : "0E:12:34:56:78",
		'wifi_ssid' : "STC-Wonderful"
	},
	"6": {
		'hostname' : 'localhost',
		'time_server' : 'pool.ntp.org',
		'web_user' : '',
		'web_password' : 'abcd2345',
		'ap_password' : 'secretsauce',
		'redact_passwords' : false
	},
	"7": {
		"weather_token":"some token",
		"weather_latitude":"21.2",
		"weather_longitude":"-37.1",
		"units":"imperial",
		'weather_hue': 255,
		'weather_saturation': 200,
		'weather_value': 210,
		'set_icon_weather': 'To'
	},
	"8": {
		'screen_saver' : '1',
		'screen_saver_delay' : '53',
		'matrix_hue': 255,
		'matrix_saturation': 200,
		'matrix_value': 210,
		'set_icon_matrix': 'You'
	}
}

var broadcastUpdate = function(conn, field, value) {
	var redactedValue = redactSecretValues({[field]: value})[field];
	var json = JSON.stringify({
		type: 'sv.update',
		value: {[field]: redactedValue}
	});
	console.log(json);
	try {
		conn.send(json);
	} catch (e) {
		console.log(e);
	}
}

var updateValue = function(conn, screen, pair) {
	console.log(screen);
	console.log(pair);
	var index = pair.indexOf(':');

	var key = pair.substring(0, index);
	var value = pair.substring(index+1);
	try {
		value = JSON.parse(value);
	} catch (e) {

	}

	if (key === 'redact_passwords') {
		redactSecrets = value === true || value === 'true';
		state[screen][key] = redactSecrets;
		broadcastUpdate(conn, key, redactSecrets);
		return;
	}

	if (redactSecrets && secrets.indexOf(key) !== -1 && value === '*******') {
		broadcastUpdate(conn, key, state[screen][key]);
		return;
	}

	state[screen][key] = value;

	broadcastUpdate(conn, key, state[screen][key]);
}

var updateHue = function(conn) {
	// var hue = state['2']['led_hue'];
	// hue = (hue + 5) % 256;
	// updateValue(conn, 2, "led_hue:" + hue);

	// var intensity = state['2']['led_value'];
	// intensity = (intensity + 2) % 256;
	// updateValue(conn, 2, "led_value:" + intensity);
	// var val = state['1']['time_or_date'];
	// val = (val + 1) % 3;
	// updateValue(conn, 1, "time_or_date:" + val)
}

wss.on('connection', function(conn) {
	wssConn = conn;

    console.log('connected');
	var hueTimer = setInterval(updateHue, 500, conn);

    //connection is up, let's add a simple simple event
	conn.on('message', function(data, isBinary) {

        //log the received message and send it back to the client
        console.log('received: %s', data);
        var message = isBinary ? data : data.toString();
    	var code = parseInt(message.substring(0, message.indexOf(':')));

    	switch (code) {
    	case 0:
    		sendPages(conn);
    		break;
    	case 1:
    		sendClockValues(conn);
    		break;
    	case 2:
    		sendLEDValues(conn);
    		break;
    	case 3:
    		sendFacesValues(conn);
    		break;
    	case 4:
    		sendMQTTValues(conn);
    		break;
    	case 5:
    		sendInfoValues(conn);
    		break;
    	case 6:
    		sendNetwork(conn);
    		break;
    	case 7:
    		sendWeatherValues(conn);
    		break;
    	case 8:
    		sendMatrix(conn);
    		break;
    	case 9:
    		message = message.substring(message.indexOf(':')+1);
    		var screen = message.substring(0, message.indexOf(':'));
    		var pair = message.substring(message.indexOf(':')+1);
    		updateValue(conn, screen, pair);
    		break;
    	}
    });

	conn.on('close', function() {
		clearInterval(hueTimer);
	});
});

//start our server
server.listen(process.env.PORT || 8080, function() {
    console.log('Server started on port' + server.address().port + ':)');
});

