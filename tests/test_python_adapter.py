"""Smoke-check that the shipped ctypes adapter agrees with the DLL ABI."""

import ctypes
import unittest


class PythonAdapterTests(unittest.TestCase):
    """Imports the actual adapter and validates its version guard."""

    def test_adapter_abi_version(self) -> None:
        import mt5bridge_py

        self.assertEqual(mt5bridge_py._ABI_VERSION, 8)
        self.assertEqual(mt5bridge_py._lib.mt5bridge_abi_version(), 8)
        self.assertEqual(mt5bridge_py._TRADE_API_VERSION, 2)
        self.assertEqual(mt5bridge_py._lib.mt5bridge_trade_api_version(), 2)
        self.assertEqual(ctypes.sizeof(mt5bridge_py.Mt5OrdersRequest), 32)
        self.assertEqual(ctypes.sizeof(mt5bridge_py.Mt5PositionsRequest), 40)
        self.assertEqual(ctypes.sizeof(mt5bridge_py.Mt5HistoryOrdersRequest), 48)
        self.assertEqual(ctypes.sizeof(mt5bridge_py.Mt5HistoryDealsRequest), 56)
        self.assertEqual(ctypes.sizeof(mt5bridge_py.Mt5OrderSnapshot), 472)
        self.assertEqual(ctypes.sizeof(mt5bridge_py.Mt5PositionSnapshot), 440)
        self.assertEqual(ctypes.sizeof(mt5bridge_py.Mt5DealSnapshot), 440)
        api = mt5bridge_py.manager_api_v1()
        self.assertIsNotNone(api)
        self.assertEqual(api.struct_size, 48)
        self.assertEqual(ctypes.sizeof(mt5bridge_py.Mt5ManagerOptionsV1), 32)
        self.assertEqual(ctypes.sizeof(mt5bridge_py.Mt5ManagerIntentV1), 64)
        self.assertEqual(ctypes.sizeof(mt5bridge_py.Mt5ManagerSnapshotV1), 152)
        self.assertEqual(ctypes.sizeof(mt5bridge_py.Mt5ManagerEventV1), 168)
        self.assertNotEqual(mt5bridge_py._lib.mt5bridge_manager_api_v1(0, ctypes.byref(api)), 0)
        self.assertEqual(api.stop(0), 0)
        self.assertNotEqual(api.snapshot(0, ctypes.byref(mt5bridge_py.Mt5ManagerSnapshotV1())), 0)


if __name__ == "__main__":
    unittest.main()
