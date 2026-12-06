// wcss.ko - raw access to the WCN3990/SM8150 WLAN subsystem (WCSS) for PHY-debug ADC capture.
//
// /dev/wcss:
//   pread/pwrite at offset O (4-byte aligned, 32-bit units): MMIO at 0x18800000 + O
//   ioctl WCSS_IOC_ALLOC (u64 in: size, out: iova)  allocate DMA buffer on the icnss device
//            (lives in the WLAN SMMU domain, so WCSS bus masters can write it)
//   ioctl WCSS_IOC_FREE
//   ioctl WCSS_IOC_INFO  (struct wcss_info out)
//   mmap offset 0          -> the DMA buffer (cached=off, coherent)
//   mmap offset 1<<30      -> the MMIO window (device memory), for fast polling
//   mmap offset 2<<30      -> cacheable view of the DMA buffer (reader must dc civac before reading)
#include <linux/module.h>
#include <linux/miscdevice.h>
#include <linux/fs.h>
#include <linux/io.h>
#include <linux/uaccess.h>
#include <linux/platform_device.h>
#include <linux/dma-mapping.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/iommu.h>
#include <linux/bitmap.h>
#include <asm/dma-iommu.h>
#include <linux/dma-mapping-fast.h>

static struct iommu_domain *dom;
static iommu_fault_handler_t old_handler;
static void *old_token;
static atomic_t nfaults = ATOMIC_INIT(0);
static unsigned long last_fault_iova;
static int last_fault_flags;

static int wcss_fault(struct iommu_domain *d, struct device *dev, unsigned long iova, int flags, void *tok)
{
	atomic_inc(&nfaults);
	last_fault_iova = iova;
	last_fault_flags = flags;
	pr_err_ratelimited("wcss: SMMU fault iova 0x%lx flags 0x%x (terminated)\n", iova, flags);
	return 0; /* handled -> arm-smmu terminates the transaction; unhandled would BUG() (fatal domain) */
}

#define WCSS_PHYS 0x18800000UL
#define WCSS_SIZE 0x00800000UL
#define MMIO_MMAP_OFF (1UL << 30)
#define CACHED_MMAP_OFF (2UL << 30)

#define WCSS_IOC_ALLOC _IOWR('W', 1, __u64)
#define WCSS_IOC_FREE  _IO('W', 2)
#define WCSS_IOC_INFO  _IOR('W', 3, struct wcss_info)
#define WCSS_IOC_FILL  _IOW('W', 4, __u32)
#define WCSS_IOC_FAULT _IOR('W', 5, __u64[2])

/* raw WMI command send through qcacld (symbols resolved with kallsyms) */
struct wcss_wmi { __u32 cmd_id; __u32 len; __u8 data[1024]; };
#define WCSS_IOC_WMI _IOW('W', 6, struct wcss_wmi)
#define WCSS_IOC_LOGCFG _IO('W', 7)
/* alias: map [iova, iova+len) in the icnss SMMU domain onto the pages of the DMA buffer range
 * [ring_off, ring_off+ring_len), repeated. A linear DMA into the alias then wraps through a physical ring. */
struct wcss_alias { __u64 iova, len, ring_off, ring_len; };
#define WCSS_IOC_ALIAS _IOWR('W', 8, struct wcss_alias)
#define WCSS_IOC_UNALIAS _IO('W', 9)
static struct wcss_alias alias;
#include <linux/kallsyms.h>
#include <linux/skbuff.h>
typedef void *(*cds_get_context_t)(int);
typedef struct sk_buff *(*wmi_buf_alloc_fl_t)(void *, u32, const char *, u32);
typedef int (*wmi_cmd_send_fl_t)(void *, struct sk_buff *, u32, u32, const char *, u32);
typedef void (*wmi_buf_free_t)(struct sk_buff *);
#define QDF_MODULE_ID_WMA 54

static long wcss_wmi_send(struct wcss_wmi *w)
{
	cds_get_context_t get_ctx = (void *)kallsyms_lookup_name("cds_get_context");
	wmi_buf_alloc_fl_t alloc = (void *)kallsyms_lookup_name("wmi_buf_alloc_fl");
	wmi_cmd_send_fl_t send = (void *)kallsyms_lookup_name("wmi_unified_cmd_send_fl");
	wmi_buf_free_t bfree = (void *)kallsyms_lookup_name("wmi_buf_free");
	void **wma, *wmi;
	struct sk_buff *b;
	int r;
	if (!get_ctx || !alloc || !send || !bfree) return -ENOSYS;
	if (w->len > sizeof(w->data) || w->len < 4) return -EINVAL;
	wma = get_ctx(QDF_MODULE_ID_WMA);
	if (!wma || !(wmi = wma[0])) return -ENODEV;
	{
		int (*chk)(void *, void *, u32, u32) = (void *)kallsyms_lookup_name("wmitlv_check_command_tlv_params");
		if (chk) pr_info("wcss: tlv check -> %d\n", chk(NULL, w->data, w->len, w->cmd_id));
	}
	b = alloc(wmi, w->len, "wcss", 1);
	if (!b) return -ENOMEM;
	memcpy(b->data, w->data, w->len);
	r = send(wmi, b, w->len, w->cmd_id, "wcss", 2);
	if (r) bfree(b);
	pr_info("wcss: wmi cmd 0x%x len %u -> %d\n", w->cmd_id, w->len, r);
	return r ? -EIO : 0;
}

struct wcss_info {
	__u64 buf_size;
	__u64 buf_iova;
	__u64 buf_phys0; /* phys of first page, if known */
};

static void __iomem *regs;
static struct device *icnss_dev;
static void *buf_va;
static dma_addr_t buf_iova;
static size_t buf_size;
static DEFINE_MUTEX(lock);

static char *devname = "18800000.qcom,icnss";
module_param(devname, charp, 0444);

static ssize_t wcss_read(struct file *f, char __user *ubuf, size_t len, loff_t *pos)
{
	size_t i;
	u32 v;
	if ((*pos & 3) || (len & 3) || *pos < 0 || *pos + len > WCSS_SIZE)
		return -EINVAL;
	for (i = 0; i < len; i += 4) {
		v = readl_relaxed(regs + *pos + i);
		if (put_user(v, (u32 __user *)(ubuf + i)))
			return -EFAULT;
	}
	*pos += len;
	return len;
}

static ssize_t wcss_write(struct file *f, const char __user *ubuf, size_t len, loff_t *pos)
{
	size_t i;
	u32 v;
	if ((*pos & 3) || (len & 3) || *pos < 0 || *pos + len > WCSS_SIZE)
		return -EINVAL;
	for (i = 0; i < len; i += 4) {
		if (get_user(v, (const u32 __user *)(ubuf + i)))
			return -EFAULT;
		writel(v, regs + *pos + i);
	}
	*pos += len;
	return len;
}

static loff_t wcss_llseek(struct file *f, loff_t off, int whence)
{
	return fixed_size_llseek(f, off, whence, WCSS_SIZE);
}

/* Alias IOVA is obtained legitimately: a coherent allocation of the alias length gives a fresh, TLB-clean IOVA
 * range that only we use (never stale IOVA the hardware may still reference: faults there are fatal, PS_HOLD).
 * Its PTEs are then re-pointed at the ring pages. dma_free_coherent later frees its own pages by its page array
 * and unmaps the range, whatever the PTEs point to. */
static void *abuf_va;
static dma_addr_t abuf_iova;

static void alias_unmap(void)
{
	if (abuf_va) {
		dma_free_coherent(icnss_dev, alias.len, abuf_va, abuf_iova);
		pr_info("wcss: alias freed %#llx len %#llx\n", alias.iova, alias.len);
	}
	abuf_va = NULL;
	memset(&alias, 0, sizeof(alias));
}

static long alias_map(struct wcss_alias *a)
{
	u64 o, k;
	int ret = 0;
	if (!dom || !buf_va) return -EINVAL;
	if ((a->len | a->ring_off | a->ring_len) & (PAGE_SIZE - 1)) return -EINVAL;
	if (!a->ring_len || a->ring_off + a->ring_len > buf_size || a->len % a->ring_len) return -EINVAL;
	alias_unmap();
	abuf_va = dma_alloc_coherent(icnss_dev, a->len, &abuf_iova, GFP_KERNEL);
	if (!abuf_va) { pr_err("wcss: alias: cannot allocate %#llx\n", a->len); return -ENOMEM; }
	a->iova = abuf_iova;
	alias.iova = a->iova; alias.len = a->len; /* for alias_unmap on failure */
	for (o = 0; o < a->len; o += a->ring_len) {
		for (k = 0; k < a->ring_len; ) {
			phys_addr_t p = iommu_iova_to_phys(dom, buf_iova + a->ring_off + k);
			u64 run = PAGE_SIZE;
			size_t u;
			if (!p) { pr_err("wcss: alias: no phys for iova %#llx\n", buf_iova + a->ring_off + k); ret = -EFAULT; goto fail; }
			while (k + run < a->ring_len && iommu_iova_to_phys(dom, buf_iova + a->ring_off + k + run) == p + run)
				run += PAGE_SIZE;
			u = iommu_unmap(dom, a->iova + o + k, run);
			ret = iommu_map(dom, a->iova + o + k, p, run, IOMMU_READ | IOMMU_WRITE);
			if (ret || u != run) { pr_err("wcss: alias: remap %#llx -> %pa len %#llx = %d (unmapped %zx)\n", a->iova + o + k, &p, run, ret, u); if (!ret) ret = -EIO; goto fail; }
			k += run;
		}
	}
	alias = *a;
	pr_info("wcss: alias %#llx len %#llx -> buf+%#llx ring %#llx\n", a->iova, a->len, a->ring_off, a->ring_len);
	return 0;
fail:
	alias_unmap();
	return ret;
}

static void buf_free(void)
{
	alias_unmap();
	if (buf_va) {
		dma_free_coherent(icnss_dev, buf_size, buf_va, buf_iova);
		buf_va = NULL;
		buf_size = 0;
		buf_iova = 0;
	}
}

static long wcss_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	long ret = 0;
	u64 v;
	mutex_lock(&lock);
	switch (cmd) {
	case WCSS_IOC_ALLOC:
		if (copy_from_user(&v, (void __user *)arg, sizeof(v))) { ret = -EFAULT; break; }
		buf_free();
		v = PAGE_ALIGN(v);
		buf_va = dma_alloc_coherent(icnss_dev, v, &buf_iova, GFP_KERNEL);
		if (!buf_va) { ret = -ENOMEM; break; }
		buf_size = v;
		memset(buf_va, 0, buf_size);
		v = buf_iova;
		pr_info("wcss: alloc %zu bytes iova %pad va %p\n", buf_size, &buf_iova, buf_va);
		if (copy_to_user((void __user *)arg, &v, sizeof(v))) ret = -EFAULT;
		break;
	case WCSS_IOC_FREE:
		buf_free();
		break;
	case WCSS_IOC_FILL: {
		u32 pat = (u32)arg;
		size_t i;
		if (!buf_va) { ret = -EINVAL; break; }
		for (i = 0; i < buf_size / 4; i++)
			((u32 *)buf_va)[i] = pat;
		wmb();
		break;
	}
	case WCSS_IOC_INFO: {
		struct wcss_info inf = { buf_size, buf_iova, 0 };
		if (buf_va && is_vmalloc_addr(buf_va))
			inf.buf_phys0 = page_to_phys(vmalloc_to_page(buf_va));
		else if (buf_va)
			inf.buf_phys0 = virt_to_phys(buf_va);
		if (copy_to_user((void __user *)arg, &inf, sizeof(inf))) ret = -EFAULT;
		break;
	}
	case WCSS_IOC_WMI: {
		struct wcss_wmi *w = kmalloc(sizeof(*w), GFP_KERNEL);
		if (!w) { ret = -ENOMEM; break; }
		if (copy_from_user(w, (void __user *)arg, sizeof(*w))) ret = -EFAULT;
		else ret = wcss_wmi_send(w);
		kfree(w);
		break;
	}
	case WCSS_IOC_LOGCFG: {
		void (*setmc)(u8) = (void *)kallsyms_lookup_name("cds_set_multicast_logging");
		int (*rep)(void *, bool) = (void *)kallsyms_lookup_name("dbglog_report_enable");
		int (*lvl)(void *, u32) = (void *)kallsyms_lookup_name("dbglog_set_log_lvl");
		int (*modlvl)(void *, u32, bool) = (void *)kallsyms_lookup_name("dbglog_module_log_enable");
		cds_get_context_t get_ctx = (void *)kallsyms_lookup_name("cds_get_context");
		void **wma = get_ctx ? get_ctx(QDF_MODULE_ID_WMA) : NULL;
		if (!setmc || !rep || !lvl || !wma || !wma[0]) { ret = -ENOSYS; break; }
		setmc(1);
		pr_info("wcss: logcfg report %d lvl %d\n", rep(wma[0], true), lvl(wma[0], (u32)arg));
		(void)modlvl;
		break;
	}
	case WCSS_IOC_ALIAS: {
		struct wcss_alias a;
		if (copy_from_user(&a, (void __user *)arg, sizeof(a))) { ret = -EFAULT; break; }
		ret = alias_map(&a);
		if (!ret && copy_to_user((void __user *)arg, &a, sizeof(a))) ret = -EFAULT;
		break;
	}
	case WCSS_IOC_UNALIAS:
		alias_unmap();
		break;
	case WCSS_IOC_FAULT: {
		u64 fl[2] = { atomic_read(&nfaults), last_fault_iova | ((u64)last_fault_flags << 48) };
		if (copy_to_user((void __user *)arg, fl, sizeof(fl))) ret = -EFAULT;
		break;
	}
	default:
		ret = -ENOTTY;
	}
	mutex_unlock(&lock);
	return ret;
}

static int wcss_mmap(struct file *f, struct vm_area_struct *vma)
{
	unsigned long off = vma->vm_pgoff << PAGE_SHIFT;
	unsigned long len = vma->vm_end - vma->vm_start;
	if (off == MMIO_MMAP_OFF) {
		if (len > WCSS_SIZE) return -EINVAL;
		vma->vm_page_prot = pgprot_noncached(vma->vm_page_prot);
		return io_remap_pfn_range(vma, vma->vm_start, WCSS_PHYS >> PAGE_SHIFT, len, vma->vm_page_prot);
	}
	if (off == CACHED_MMAP_OFF) {
		/* cacheable view of the DMA buffer: the reader invalidates lines itself (dc civac) before reading
		 * what the device wrote; never write through this view */
		unsigned long k;
		if (!buf_va || !dom || len > buf_size) return -EINVAL;
		for (k = 0; k < len; k += PAGE_SIZE) {
			phys_addr_t p = iommu_iova_to_phys(dom, buf_iova + k);
			int r;
			if (!p) return -EFAULT;
			r = remap_pfn_range(vma, vma->vm_start + k, p >> PAGE_SHIFT, PAGE_SIZE, vma->vm_page_prot);
			if (r) return r;
		}
		return 0;
	}
	if (off != 0 || !buf_va || len > buf_size) return -EINVAL;
	vma->vm_pgoff = 0;
	return dma_mmap_coherent(icnss_dev, vma, buf_va, buf_iova, len);
}

static const struct file_operations fops = {
	.owner = THIS_MODULE,
	.read = wcss_read,
	.write = wcss_write,
	.llseek = wcss_llseek,
	.unlocked_ioctl = wcss_ioctl,
	.compat_ioctl = wcss_ioctl,
	.mmap = wcss_mmap,
};

static struct miscdevice mdev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "wcss",
	.fops = &fops,
	.mode = 0600,
};

static int __init wcss_init(void)
{
	int ret;
	icnss_dev = bus_find_device_by_name(&platform_bus_type, NULL, devname);
	if (!icnss_dev) {
		pr_err("wcss: device %s not found\n", devname);
		return -ENODEV;
	}
	regs = ioremap(WCSS_PHYS, WCSS_SIZE);
	if (!regs) { put_device(icnss_dev); return -ENOMEM; }
	ret = misc_register(&mdev);
	if (ret) { iounmap(regs); put_device(icnss_dev); return ret; }
	dom = iommu_get_domain_for_dev(icnss_dev);
	if (dom) {
		old_handler = dom->handler;
		old_token = dom->handler_token;
		iommu_set_fault_handler(dom, wcss_fault, NULL);
		pr_info("wcss: fault handler hooked (old %pS)\n", old_handler);
	}
	pr_info("wcss: ready, icnss dev %s, dma_ops %pS\n", dev_name(icnss_dev), get_dma_ops(icnss_dev));
	return 0;
}

static void __exit wcss_exit(void)
{
	if (dom) iommu_set_fault_handler(dom, old_handler, old_token);
	misc_deregister(&mdev);
	buf_free();
	iounmap(regs);
	put_device(icnss_dev);
}

module_init(wcss_init);
module_exit(wcss_exit);
MODULE_LICENSE("GPL");
