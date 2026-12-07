import argparse
import io
import os
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path


REPO_ROOT = Path(__file__).resolve().parents[2]
GENERATOR_ROOT = REPO_ROOT / "generator"

if str(GENERATOR_ROOT) not in sys.path:
    sys.path.insert(0, str(GENERATOR_ROOT))

import parser as service_parser
from passes.consolidate import pass_consolidate
from passes.synthesize import pass_synthesize
from passes.validate import derive_service_id, pass_validate, MAX_SERVICE_ID
from common.shared import FunctionObject, ServiceObject, VariableObject
from languages.langc import CGenerator, CodeWriter, define_status_body, write_server_deserializer, write_client_deserializer


def parse_services(service_path: Path):
    context = service_parser.ParseContext(str(service_path))
    service_parser.parse_file(context, str(service_path))
    services = context.get_services()
    for service in services:
        pass_synthesize(service)
        pass_consolidate(service)
    pass_validate(services)
    return services


class GeneratorTests(unittest.TestCase):
    def test_generated_unset_variants(self):
        compiler = shutil.which(os.environ.get("CC", "cc"))
        if compiler is None:
            self.skipTest("C compiler unavailable")
        service = parse_services(REPO_ROOT / "tests/protocols/test_service.gr")[0]
        source = r'''
#include <assert.h>
#include "test_utils_service.h"

int main(void)
{
    char wire[512];
    gracht_buffer_t buffer = { .data = wire, .limit = sizeof(wire) };
    struct test_account_owner owner;
    struct test_account_owner decoded;
    test_account_owner_init(&owner);
    test_account_owner_init(&decoded);
    assert(owner.type_type == TEST_ACCOUNT_OWNER_TYPE_UNSET);
    serialize_test_account_owner(&buffer, &owner);
    assert(!buffer.error && buffer.index == 1 && wire[0] == 0);
    serialize_uint32(&buffer, 99);
    buffer.limit = buffer.index;
    buffer.index = 0;
    deserialize_test_account_owner(&buffer, &decoded);
    assert(!buffer.error && decoded.type_type == TEST_ACCOUNT_OWNER_TYPE_UNSET);
    assert(deserialize_uint32(&buffer) == 99 && !buffer.error);

    struct test_owner_business business = { .id = 7, .name = "business" };
    test_account_owner_type_set_owner_business(&owner, &business);
    buffer = (gracht_buffer_t){ .data = wire, .limit = sizeof(wire) };
    serialize_test_account_owner(&buffer, &owner);
    assert(!buffer.error);
    buffer.limit = buffer.index;
    buffer.index = 0;
    deserialize_test_account_owner(&buffer, &decoded);
    assert(!buffer.error && decoded.type_type == TEST_ACCOUNT_OWNER_TYPE_B);
    assert(decoded.type.b.id == 7 && strcmp(decoded.type.b.name, "business") == 0);
    test_account_owner_type_clear(&decoded);
    test_account_owner_type_clear(&owner);
    assert(owner.type_type == TEST_ACCOUNT_OWNER_TYPE_UNSET);
    assert(decoded.type_type == TEST_ACCOUNT_OWNER_TYPE_UNSET);
    buffer = (gracht_buffer_t){ .data = wire, .limit = sizeof(wire) };
    serialize_test_account_owner(&buffer, &owner);
    assert(!buffer.error && buffer.index == 1);
    buffer.limit = buffer.index;
    buffer.index = 0;
    deserialize_test_account_owner(&buffer, &decoded);
    assert(!buffer.error && decoded.type_type == TEST_ACCOUNT_OWNER_TYPE_UNSET);

    owner.type_type = 255;
    buffer = (gracht_buffer_t){ .data = wire, .limit = sizeof(wire) };
    serialize_test_account_owner(&buffer, &owner);
    assert(buffer.error == EPROTO);
    buffer = (gracht_buffer_t){ .data = wire, .limit = 1 };
    deserialize_test_account_owner(&buffer, &decoded);
    assert(buffer.error == EPROTO);
    test_account_owner_destroy(&owner);
    test_account_owner_destroy(&decoded);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as directory:
            CGenerator().generate_shared_header(service, directory)
            executable = Path(directory, "variant-test")
            command = [compiler, "-std=gnu11", "-Werror=incompatible-pointer-types",
                       "-I" + str(REPO_ROOT / "include"), "-I" + directory,
                       "-x", "c", "-", "-o", str(executable)]
            command.extend(shlex.split(os.environ.get("GRACHT_TEST_CFLAGS", "")))
            subprocess.run(command, input=source, text=True, check=True)
            subprocess.run([str(executable)], check=True)

    def test_generated_codec_safety(self):
        compiler = shutil.which(os.environ.get("CC", "cc"))
        if compiler is None:
            self.skipTest("C compiler unavailable")
        service = parse_services(REPO_ROOT / "tests/protocols/test_service.gr")[0]
        with tempfile.TemporaryDirectory() as directory:
            generator = CGenerator()
            generator.generate_shared_header(service, directory)
            helpers = io.StringIO()
            writer = CodeWriter(helpers)
            for name, typename in [("probe", "transaction"), ("bytes", "uint64"), ("strings", "string")]:
                function = FunctionObject(name, 20, [], [VariableObject(typename, "items", True),
                                                       VariableObject("uint32", "trailer", False)])
                writer.writeln(generator.get_function_status_prototype(service, function) + " {")
                define_status_body(service, function, writer)
                writer.writeln("}")
            function = next(function for function in service.get_functions() if function.get_name() == "transfer_many")
            writer.writeln(generator.get_server_callback_prototype(service, function) + ";")
            write_server_deserializer(service, function, writer)
            event = next(event for event in service.get_events() if event.get_name() == "myevent")
            generator.define_client_events(service, writer)
            write_client_deserializer(service, event, writer)
            Path(directory, "codec_helpers.h").write_text(helpers.getvalue())
            executable = Path(directory, "codec-test")
            command = [compiler, "-std=gnu11", "-Werror=incompatible-pointer-types",
                       "-I" + str(REPO_ROOT / "include"), "-I" + directory,
                       str(GENERATOR_ROOT / "tests/codec_test.c"), "-o", str(executable)]
            command.extend(shlex.split(os.environ.get("GRACHT_TEST_CFLAGS", "")))
            subprocess.run(command, check=True)
            subprocess.run([str(executable)], check=True)

    def test_auto_generated_service_ids_for_new_schema(self):
        services = parse_services(REPO_ROOT / "generator/examples/test_service.gr")
        by_name = {service.get_name(): service for service in services}

        self.assertEqual(by_name["calculator"].get_id(), derive_service_id(by_name["calculator"]))
        self.assertEqual(by_name["upload"].get_id(), derive_service_id(by_name["upload"]))
        self.assertEqual(by_name["download"].get_id(), derive_service_id(by_name["download"]))
        self.assertEqual(by_name["video"].get_id(), derive_service_id(by_name["video"]))
        self.assertEqual(by_name["microphone"].get_id(), derive_service_id(by_name["microphone"]))

    def test_control_service_is_pinned_to_zero(self):
        services = parse_services(REPO_ROOT / "protocols/control.gr")
        self.assertEqual(len(services), 1)
        control = services[0]

        self.assertEqual(control.get_name(), "control")
        self.assertEqual(control.get_id(), 0)
        self.assertTrue(control.is_message())

    def test_legacy_service_keeps_explicit_id(self):
        services = parse_services(REPO_ROOT / "tests/protocols/test_service.gr")
        by_name = {service.get_name(): service for service in services}

        self.assertEqual(by_name["utils"].get_id(), 1)
        self.assertTrue(by_name["small_upload"].is_stream())
        self.assertTrue(by_name["large_download"].is_stream())

    def test_derived_service_ids_fit_the_16_bit_header(self):
        names = ["gpio", "input", "storage", "clock", "usbhost", "filesystem", "netadapter"]
        ids = [derive_service_id(ServiceObject("ctt", None, name, [], [], [], [], [])) for name in names]

        for service_id in ids:
            self.assertGreaterEqual(service_id, 1)
            self.assertLessEqual(service_id, MAX_SERVICE_ID)
        # "cttgpio" and "cttinput" got the same id when ids were 8 bit.
        self.assertEqual(len(set(ids)), len(names))

    def test_explicit_service_id_limits(self):
        with tempfile.TemporaryDirectory() as directory:
            def parse_with_id(service_id):
                path = Path(directory, "service.gr")
                path.write_text(f"namespace test\nservice ping ({service_id}) {{\n    func ping() : () = 1;\n}}\n")
                return parse_services(path)[0]

            self.assertEqual(parse_with_id("0x1234").get_id(), 0x1234)
            self.assertEqual(parse_with_id("0xFFFE").get_id(), MAX_SERVICE_ID)
            # 0xFFFF means all services in subscribe and unsubscribe.
            with self.assertRaises(ValueError):
                parse_with_id("0xFFFF")
            with self.assertRaises(ValueError):
                parse_with_id("0x10000")

    def test_generated_code_sends_16_bit_service_ids(self):
        with tempfile.TemporaryDirectory() as directory:
            service_path = Path(directory, "service.gr")
            service_path.write_text(
                "namespace test\nservice ping (0x1234) {\n    func ping() : () = 1;\n    event pong : (int value) = 2;\n}\n")
            args = argparse.Namespace(trace=False, service=str(service_path), include=None, out=directory,
                                      client=True, server=True, lang_c=True)
            service_parser.main(args)

            header = Path(directory, "test_ping_service.h").read_text()
            client = Path(directory, "test_ping_service_client.c").read_text()
            server = Path(directory, "test_ping_service_server.c").read_text()

            self.assertIn("#define SERVICE_TEST_PING_ID 4660", header)
            # The message header carries the service id as 16 bit, and so does
            # the argument of the control service's subscribe and unsubscribe.
            self.assertEqual(client.count("serialize_uint16(&__buffer, 4660);"), 3)
            self.assertEqual(client.count("serialize_uint16(&__buffer, 0);"), 2)
            self.assertEqual(server.count("serialize_uint16(&__buffer, 4660);"), 2)
            self.assertNotIn("serialize_uint8(&__buffer, 4660);", client + server)

    def test_stream_services_synthesize_expected_operations(self):
        services = parse_services(REPO_ROOT / "generator/examples/test_service.gr")
        by_name = {service.get_name(): service for service in services}

        self.assertEqual(by_name["upload"].get_options()["chunk_size"], 1024 * 1024)
        self.assertEqual([func.get_name() for func in by_name["upload"].get_functions()],
                         ["open", "write_chunk", "finish", "close"])

        self.assertEqual([func.get_name() for func in by_name["download"].get_functions()],
                         ["open", "read_chunk", "close"])

        self.assertEqual([func.get_name() for func in by_name["video"].get_functions()],
                         ["open", "pause", "resume", "close"])
        self.assertEqual([evt.get_name() for evt in by_name["video"].get_events()], ["chunk"])

        self.assertEqual([func.get_name() for func in by_name["microphone"].get_functions()],
                         ["open", "write_chunk", "pause", "resume", "close"])

    def test_generation_emits_expected_files_and_ids(self):
        service_path = REPO_ROOT / "generator/examples/test_service.gr"
        with tempfile.TemporaryDirectory() as out_dir:
            args = argparse.Namespace(
                trace=False,
                service=str(service_path),
                include=None,
                out=out_dir,
                client=True,
                server=True,
                lang_c=True,
            )
            service_parser.main(args)

            out_root = Path(out_dir)
            expected_files = {
                "gracht_calculator_service.h",
                "gracht_upload_service.h",
                "gracht_download_service.h",
                "gracht_video_service.h",
                "gracht_microphone_service.h",
                "gracht_video_service_client.c",
                "gracht_upload_service_server.c",
            }
            self.assertTrue(expected_files.issubset({path.name for path in out_root.iterdir()}))

            upload_header = (out_root / "gracht_upload_service.h").read_text()
            video_header = (out_root / "gracht_video_service.h").read_text()
            upload_client = (out_root / "gracht_upload_service_client.c").read_text()
            upload_server = (out_root / "gracht_upload_service_server.c").read_text()
            calculator_client = (out_root / "gracht_calculator_service_client.c").read_text()
            video_client = (out_root / "gracht_video_service_client.c").read_text()

            self.assertIn("#define SERVICE_GRACHT_UPLOAD_ID", upload_header)
            self.assertIn("#define SERVICE_GRACHT_UPLOAD_OPEN_ID 1", upload_header)
            self.assertIn("#define SERVICE_GRACHT_UPLOAD_WRITE_CHUNK_ID 2", upload_header)
            self.assertIn("#define SERVICE_GRACHT_UPLOAD_FINISH_ID 3", upload_header)
            self.assertIn("#define SERVICE_GRACHT_UPLOAD_CLOSE_ID 4", upload_header)
            self.assertIn("#define SERVICE_GRACHT_VIDEO_EVENT_CHUNK_ID 5", video_header)
            self.assertIn("gracht_client_get_stream_buffer_sized", upload_client)
            self.assertIn("gracht_client_invoke_stream_sized", upload_client)
            self.assertIn("gracht_server_get_stream_buffer_sized", upload_server)
            self.assertIn("gracht_server_respond_stream", upload_server)
            self.assertIn("GRACHT_PROTOCOL_FLAG_STREAM", upload_server)
            self.assertIn("gracht_client_get_stream_buffer_sized", video_client)
            self.assertIn("gracht_client_invoke_stream_sized", video_client)
            self.assertIn("GRACHT_PROTOCOL_FLAG_STREAM", video_client)
            self.assertIn("gracht_client_get_buffer", calculator_client)
            self.assertIn("gracht_client_invoke", calculator_client)
            self.assertIn("GRACHT_PROTOCOL_INIT", calculator_client)


    def test_client_register_names_are_reserved(self):
        with tempfile.TemporaryDirectory() as directory:
            for name in ("client_register", "client_unregister"):
                path = Path(directory, "service.gr")
                path.write_text(f"namespace test\nservice ping (1) {{\n    func {name}() : () = 1;\n}}\n")
                with self.assertRaises(SystemExit):
                    parse_services(path)

    def test_generated_client_has_event_table(self):
        with tempfile.TemporaryDirectory() as directory:
            service_path = Path(directory, "service.gr")
            service_path.write_text(
                "namespace test\nservice ping (0x1234) {\n    func ping() : () = 1;\n    event pong : (int value) = 2;\n}\n")
            args = argparse.Namespace(trace=False, service=str(service_path), include=None, out=directory,
                                      client=True, server=True, lang_c=True)
            service_parser.main(args)
            header = Path(directory, "test_ping_service_client.h").read_text()
            client = Path(directory, "test_ping_service_client.c").read_text()

            # Events go to a table registered on a client, never to global functions.
            self.assertIn("struct test_ping_client_events {", header)
            self.assertIn("void (*pong)(gracht_client_t* client, void* context, const int value);", header)
            self.assertIn("int test_ping_client_register(gracht_client_t* client, "
                          "const struct test_ping_client_events* events);", header)
            self.assertIn("void test_ping_client_unregister(gracht_client_t* client);", header)
            self.assertNotIn("_invocation", header + client)
            self.assertNotIn("test_ping_client_protocol", header)
            self.assertIn("static gracht_protocol_t test_ping_client_protocol", client)
            self.assertIn("__table->pong(__client, __context, value);", client)


if __name__ == "__main__":
    unittest.main()