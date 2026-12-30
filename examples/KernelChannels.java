// SPDX-License-Identifier: Apache-2.0
// Lists the channels that xdperon leaves to the kernel, as kernel_channels.c does. The numbers are those of
// aeron/xdperon_counters.h.
import io.aeron.Aeron;
import java.net.InetAddress;
import java.nio.ByteBuffer;
import org.agrona.concurrent.status.CountersReader;

public final class KernelChannels
{
    // As the driver has it.
    private static final int COUNTER_TYPE = Integer.parseInt(
        System.getenv().getOrDefault("XDPERON_COUNTER_TYPE", "7880"));
    private static final int KERNEL_CHANNEL_TYPE = COUNTER_TYPE + 1;

    public static void main(final String[] args) throws Exception
    {
        int result;
        try (Aeron aeron = Aeron.connect(new Aeron.Context().aeronDirectoryName(args[0])))
        {
            final CountersReader counters = aeron.countersReader();
            if (counters.findByTypeIdAndRegistrationId(COUNTER_TYPE, 0) == CountersReader.NULL_COUNTER_ID)
            {
                System.err.println("the driver has no counters of xdperon's with type " + COUNTER_TYPE);
                result = 2;
            }
            else if (args.length == 3)
            {
                final boolean left = isLeftToKernel(counters, args[1], Integer.parseInt(args[2]));
                System.out.println(left ? "left to the kernel" : "not left to the kernel");
                result = left ? 1 : 0;
            }
            else
            {
                result = list(counters);
            }
        }
        System.exit(result);
    }

    static int list(final CountersReader counters)
    {
        final int[] found = { 0 };
        counters.forEach((counterId, typeId, key, label) ->
        {
            if (typeId == KERNEL_CHANNEL_TYPE && label.startsWith("xdperon: ") &&
                counters.getCounterValue(counterId) == 1)
            {
                System.out.println("port " + key.getInt(0) + ", reason " + key.getInt(4) + ": " + label);
                found[0] = 1;
            }
        });
        return found[0];
    }

    static boolean isLeftToKernel(final CountersReader counters, final String ip, final int port) throws Exception
    {
        final long address = ByteBuffer.wrap(InetAddress.getByName(ip).getAddress()).getInt() & 0xFFFF_FFFFL;
        final int id = counters.findByTypeIdAndRegistrationId(KERNEL_CHANNEL_TYPE, address << 16 | port);
        return id != CountersReader.NULL_COUNTER_ID && counters.getCounterValue(id) == 1;
    }
}
