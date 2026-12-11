// Entry point of kyber_cli. Errors are printed only: our fork never reports to Kyber's crash tracker.
import 'dart:async';
import 'dart:io';

import 'package:kyber_cli/command_runner.dart';
import 'package:kyber_cli/gen/frb_generated.dart';

Future<void> main(List<String> args) async {
  await RustLib.init();
  await runZonedGuarded(() async {
    await _flushThenExit(await KyberCliCommandRunner().run(args));
  }, (exception, stackTrace) async {
    print('An error occurred. Please try again later.\n${exception.toString()}\n${stackTrace.toString()}');
    exit(1);
  });
}

// Closes stdout and stderr, then exits with the command's status.
Future<void> _flushThenExit(int status) {
  return Future.wait<void>([stdout.close(), stderr.close()]).then<void>((_) => exit(status));
}
