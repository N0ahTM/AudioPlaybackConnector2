using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;

namespace ApcDiagnostics
{
    // These declarations expose only the leading vtable slots used for read-only
    // MMDevice enumeration; no audio client/stream is activated.
    [ComImport, Guid("A95664D2-9614-4F35-A746-DE8DB63617E6"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    internal interface Enumerator
    {
        [PreserveSig] int EnumAudioEndpoints(int flow, uint states, out Collection devices);
        [PreserveSig] int GetDefaultAudioEndpoint(int flow, int role, out Device device);
    }
    [ComImport, Guid("0BD7A1BE-7A1A-44DB-8397-CC5392387B5E"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    internal interface Collection
    {
        [PreserveSig] int GetCount(out uint count);
        [PreserveSig] int Item(uint index, out Device device);
    }
    [ComImport, Guid("D666063F-1587-4E43-81F1-B948E807363F"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    internal interface Device
    {
        [PreserveSig] int Activate(ref Guid iid, uint context, IntPtr parameters, out IntPtr instance);
        [PreserveSig] int OpenPropertyStore(uint access, out PropertyStore store);
        [PreserveSig] int GetId([MarshalAs(UnmanagedType.LPWStr)] out string id);
        [PreserveSig] int GetState(out uint state);
    }
    [StructLayout(LayoutKind.Sequential)]
    internal struct PropertyKey { public Guid Format; public uint Id; }
    [StructLayout(LayoutKind.Explicit, Size=24)]
    internal struct Variant
    {
        [FieldOffset(0)] public ushort Type;
        [FieldOffset(8)] public IntPtr Pointer;
    }
    [ComImport, Guid("886D8EEB-8CF2-4446-8D02-CDBA1DBDCF99"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    internal interface PropertyStore
    {
        [PreserveSig] int GetCount(out uint count);
        [PreserveSig] int GetAt(uint index, out PropertyKey key);
        [PreserveSig] int GetValue(ref PropertyKey key, out Variant value);
    }
    public sealed class Endpoint
    {
        public string Flow { get; set; }
        public string Id { get; set; }
        public string Name { get; set; }
        public string NameError { get; set; }
        public uint State { get; set; }
        public bool DefaultMultimedia { get; set; }
    }
    public static class AudioEndpoints
    {
        [DllImport("ole32.dll")] private static extern int PropVariantClear(ref Variant value);
        public static Endpoint[] Read()
        {
            var result = new List<Endpoint>();
            var enumerator = (Enumerator)Activator.CreateInstance(Type.GetTypeFromCLSID(
                new Guid("BCDE0395-E52F-467C-8E3D-C4579291692E")));
            try
            {
                for (int flow = 0; flow < 2; flow++)
                {
                    string defaultId = null;
                    Device defaultDevice;
                    int status = enumerator.GetDefaultAudioEndpoint(flow, 1, out defaultDevice);
                    if (status >= 0)
                    {
                        try { Marshal.ThrowExceptionForHR(defaultDevice.GetId(out defaultId)); }
                        finally { Marshal.ReleaseComObject(defaultDevice); }
                    }
                    else if (status != unchecked((int)0x80070490)) Marshal.ThrowExceptionForHR(status);
                    Collection devices;
                    Marshal.ThrowExceptionForHR(enumerator.EnumAudioEndpoints(flow, 15, out devices));
                    try
                    {
                        uint count;
                        Marshal.ThrowExceptionForHR(devices.GetCount(out count));
                        for (uint i = 0; i < count; i++)
                        {
                            Device device;
                            Marshal.ThrowExceptionForHR(devices.Item(i, out device));
                            try
                            {
                                string id; uint state;
                                Marshal.ThrowExceptionForHR(device.GetId(out id));
                                Marshal.ThrowExceptionForHR(device.GetState(out state));
                                string name = null;
                                string nameError = null;
                                try
                                {
                                    PropertyStore store;
                                    Marshal.ThrowExceptionForHR(device.OpenPropertyStore(0, out store));
                                    try
                                    {
                                    var key = new PropertyKey { Format = new Guid("A45C254E-DF1C-4EFD-8020-67D146A850E0"), Id = 14 };
                                    Variant value;
                                    Marshal.ThrowExceptionForHR(store.GetValue(ref key, out value));
                                    try { name = value.Type == 31 ? Marshal.PtrToStringUni(value.Pointer) : null; }
                                    finally { PropVariantClear(ref value); }
                                    }
                                    finally { Marshal.ReleaseComObject(store); }
                                }
                                catch (COMException error) { nameError = "0x" + error.HResult.ToString("X8"); }
                                result.Add(new Endpoint { Flow = flow == 0 ? "Render" : "Capture", Id = id,
                                    Name = name, NameError = nameError, State = state, DefaultMultimedia = id == defaultId });
                            }
                            finally { Marshal.ReleaseComObject(device); }
                        }
                    }
                    finally { Marshal.ReleaseComObject(devices); }
                }
            }
            finally { Marshal.ReleaseComObject(enumerator); }
            return result.ToArray();
        }
    }
}
