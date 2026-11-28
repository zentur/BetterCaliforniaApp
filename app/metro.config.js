const { getDefaultConfig } = require('expo/metro-config');

const config = getDefaultConfig(__dirname);

// Avoid macOS Watchman hangs on ~/Documents when Watchman lacks Documents folder permission
config.resolver.useWatchman = false;

module.exports = config;
